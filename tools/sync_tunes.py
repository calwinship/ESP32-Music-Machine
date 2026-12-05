#!/usr/bin/env python3
"""Convert recordings/ to device tunes, write INDEX.BIN, build a FAT image and write it to the board's SD card
(default) or, with --built-in, to ONLY the S3's `tunes` flash partition.

Run through ./sync-tunes (IDF Python env). Steps:
  1. recordings/*.m4a|.mp3 -> title (file name, trimmed, NFC) and a stable tune ID (FNV-1a of the normalised title).
     --library NAME: recordings/NAME/ and markers/NAME/ instead (another board's tunes). If markers/NAME/library.txt
     gives `speeds:`, each recording becomes one tune: every speed in turn (time-stretched, same pitch), so the
     start of each play is known exactly and nothing is guessed.
  2. ffmpeg -> MP3 CBR mono (cached in build-tunes/cache; at the end of a run, cache files that no library uses
     any more are deleted, recordings never). Our own parser walks the frames, drops the Info/LAME frame
     and records, for every second, where decoding must start so that seeking to any sample in it is exact.
  3. markers/<title>.txt (git-tracked) gives the start time of each play (and icon, colour, artist; without an
     `artist:` line the recording's own artist tag is used); markers/sets.txt pairs tunes into sets of
     two (written into INDEX.BIN as each tune's partner). Missing file -> sync-tunes guesses every
     play's start (play 1 by loudness, later plays by tempo) and writes the file; it never changes an existing file.
     ./mark "<title>" (tools/mark.py) checks or re-taps the starts by ear.
  4. Size check: SD card -> a FAT16 volume just big enough for the files (checked against the card the board reports);
     --built-in -> the `tunes` partition in firmware/s3/partitions.csv. Refuse if it doesn't fit.
  5. IDF fatfsgen.py -> raw FAT image.
     SD card: tools/board_link.py asks the running firmware to restart into sync mode, sends the image in checksummed
     pieces (the board writes, reads back and compares each), with sector 0 cleared first and written last so an
     interrupted sync never leaves a half-valid card; then the board restarts as the player and must report N tunes
     from the SD card. A card that does not hold tunes yet is only erased with --wipe-card.
     --built-in: parttool.py writes the `tunes` partition (port from tools/monitor.py --print-port, ESP32-S3 only).

Only the Python standard library is used here, so tests/host/test_sync_tunes.py runs with any python3.
"""
import argparse
import datetime
import hashlib
import json
import math
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import time
import unicodedata
import zlib
from dataclasses import dataclass, field
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
RECORDINGS = ROOT / 'recordings'
MARKERS = ROOT / 'markers'
SETS_FILE = 'sets.txt'     # in markers/: pairs of tunes, not a marker file
BUILD = ROOT / 'build-tunes'
PARTITIONS_CSV = ROOT / 'firmware' / 's3' / 'partitions.csv'
PARTITION_NAME = 'tunes'
ICONS_FILE = ROOT / 'tools' / 'icons.txt'
DEFAULT_ICON = 'music'
RECORDING_EXTS = ('.m4a', '.mp3')
IMAGE_EXTS = ('.jpg', '.jpeg', '.png', '.webp')   # a tune's picture: <title>.<ext> in markers/<lib>/ or recordings/<lib>/

# Tune format: MP3 CBR mono (listening test 2026-11-15). Bitrate: SD card 96 kbps (blind test 2026-11-25 ranked
# 96 > 64 > 48 > 32, "all pretty much the same"); built-in flash 32 kbps, which is what fits the partition.
# Sample rate: SD card 44.1 kHz since 2026-11-26, the rate the Bluetooth (A2DP) sender takes, so the board never
# resamples (user's choice); built-in flash stays 32 kHz (chosen 2026-11-15 at 32 kbps; jack only). Both are DAC
# rates verified on the board. The firmware reads the rate per tune from INDEX.BIN.
SD_BITRATE_KBPS = 96
FLASH_BITRATE_KBPS = 32
SD_SAMPLE_RATE = 44100
FLASH_SAMPLE_RATE = 32000
CHANNELS = 1

MP3_DECODER_DELAY = 529     # samples every MP3 decoder adds on top of the LAME tag's encoder delay (ffmpeg, LAME)
MAX_MARKERS = 8
MAX_TITLE_BYTES = 100
MAX_ARTIST_BYTES = 64
SECTOR = 4096               # FAT sector = flash sector, as IDF's fatfs_create_rawflash_image uses
SD_SECTOR = 512             # FAT sector on the SD card = the card's sector (FatFs needs them equal)
ROOT_ENTRIES = 512          # fatfsgen default (the built-in partition)
SD_ROOT_ENTRIES = 1024      # SD card: tunes + their images + INDEX.BIN all sit in the root directory
FAT12_MAX_CLUSTERS = 4085   # FatFs: <= this many clusters is FAT12

INDEX_MAGIC = b'TIDX'
INDEX_VERSION = 5                                   # v3 added the partner (sets of two), v4 the artist,
                                                    # v5 libraries and an image per tune
CODEC_MP3 = 1
INDEX_HEADER = struct.Struct('<4sHHB3xI')            # magic, version, tune count, codec, total length (incl. CRC)
INDEX_RECORD = {2: struct.Struct('<IIIIIHHHBBBBHI'),  # see write_index()
                3: struct.Struct('<IIIIIHHHBBBBHII'),
                4: struct.Struct('<IIIIIHHHBBBBHIIB3x'),
                5: struct.Struct('<IIIIIHHHBBBBHIIBB2x')}
INDEX_LIBS = struct.Struct('<B3x')                  # v5, after the header: library count
INDEX_LIB = struct.Struct('<IHHB3x')                # v5, each library: id, first tune, tune count, name length
MAX_LIBRARIES = 16
MAX_LIBRARY_NAME_BYTES = 40
INDEX_SECOND = struct.Struct('<II')                 # byte offset, frame number where decoding starts


class SyncError(Exception):
    """A problem the user must fix; printed without a traceback."""


# ---------------------------------------------------------------- titles and stable IDs

def tune_title(file_stem):
    """Display title: the recording's file name, NFC (macOS hands out NFD), outer whitespace trimmed."""
    return unicodedata.normalize('NFC', file_stem).strip()


def tune_key(title):
    """Matching key: NFC, case-folded, runs of whitespace collapsed. 'Ratlan bog ' and 'ratlan  Bog' match."""
    folded = unicodedata.normalize('NFC', unicodedata.normalize('NFC', title).casefold())
    return ' '.join(folded.split())


def fnv1a32(data):
    h = 0x811C9DC5
    for b in data:
        h ^= b
        h = (h * 0x01000193) & 0xFFFFFFFF
    return h


def tune_id(title):
    """Stable 32-bit ID from the normalised title, for play history in NVS. Renaming a tune changes its ID."""
    return fnv1a32(tune_key(title).encode('utf-8'))


# ---------------------------------------------------------------- marker files

_TIME_RE = re.compile(r'^(?:(\d+):)?(\d+(?:\.\d+)?)$')


def parse_time_ms(text):
    """'1:25.4' or '85.4' -> 85400. Seconds must be < 60 when minutes are given."""
    m = _TIME_RE.match(text)
    if not m:
        raise ValueError(f'not a time: {text!r} (use m:ss.s, e.g. 1:25.4)')
    minutes = int(m.group(1)) if m.group(1) is not None else 0
    seconds = float(m.group(2))
    if m.group(1) is not None and seconds >= 60:
        raise ValueError(f'seconds must be under 60 in {text!r}')
    return int(round((minutes * 60 + seconds) * 1000))


def format_time_ms(ms):
    tenths = int(round(ms / 100))
    return f'{tenths // 600}:{(tenths % 600) / 10:04.1f}'


def load_icons(path=ICONS_FILE):
    """tools/icons.txt -> {name: FontAwesome codepoint}. The same list builds the device's icon font."""
    icons = {}
    for raw in path.read_text(encoding='utf-8').splitlines():
        line = raw.split('#', 1)[0].split()
        if line:
            icons[line[0].lower()] = int(line[1], 16)
    return icons


# A tune's icon colour when its markers file has no `colour:` line: one of these (user's list, 2026-12-03).
AUTO_COLOURS = (0xF7857D, 0xEE83AF, 0xD78ADB, 0xB298F9, 0x6BADFF, 0x00C0E1, 0x00C7AE, 0x6EC272)


def djb2(data):
    """Dan Bernstein's string hash (h = h * 33 + byte, 32 bits): simple and stable."""
    h = 5381
    for b in data:
        h = (h * 33 + b) & 0xFFFFFFFF
    return h


def default_colour(title):
    """A tune's colour when its file has none: picked from AUTO_COLOURS by a hash of its normalised title, so it never
    changes (and 'Ratlan bog ' and 'ratlan  Bog' get the same one)."""
    return AUTO_COLOURS[djb2(tune_key(title).encode('utf-8')) % len(AUTO_COLOURS)]


@dataclass
class TuneFile:
    starts: list
    icon: str = None      # name from tools/icons.txt
    colour: int = None    # 0xRRGGBB
    artist: str = None    # shown under the title; None = the recording's own artist tag, if any


_KEY_RE = re.compile(r'^([A-Za-z]+)\s*:\s*(.*)$')
_COLOUR_RE = re.compile(r'^#?([0-9A-Fa-f]{6})$')


def parse_tune_file(text, duration_ms, where, icons=None):
    """Strictly parse markers/<title>.txt: one start time per line, plus optional `icon: <name>`,
    `colour: #RRGGBB` (`color` also accepted) and `artist: <name>` lines (`artist:` with nothing after it hides the
    recording's own artist); '#' followed by a space or at line start is a comment.
    icons = load_icons() to check icon names (None skips the check)."""
    out = TuneFile(starts=[])
    starts = out.starts
    for lineno, raw in enumerate(text.splitlines(), 1):
        line = re.split(r'(?:^|\s)#(?![0-9A-Fa-f]{6}\b)', raw, maxsplit=1)[0].strip()
        if not line:
            continue
        key = _KEY_RE.match(line)
        if key:
            name, value = key.group(1).lower(), key.group(2).strip()
            if name == 'icon':
                if out.icon is not None:
                    raise SyncError(f'{where}:{lineno}: icon given twice')
                value = value.lower()
                if icons is not None and value not in icons:
                    raise SyncError(f'{where}:{lineno}: unknown icon {value!r} (see tools/icons.txt)')
                out.icon = value
            elif name in ('colour', 'color'):
                if out.colour is not None:
                    raise SyncError(f'{where}:{lineno}: colour given twice')
                m = _COLOUR_RE.match(value)
                if not m:
                    raise SyncError(f'{where}:{lineno}: colour must look like #2EC4B6')
                out.colour = int(m.group(1), 16)
            elif name == 'artist':
                if out.artist is not None:
                    raise SyncError(f'{where}:{lineno}: artist given twice')
                out.artist = clean_artist(value)
                if len(out.artist.encode('utf-8')) > MAX_ARTIST_BYTES:
                    raise SyncError(f'{where}:{lineno}: artist longer than {MAX_ARTIST_BYTES} bytes')
            else:
                raise SyncError(f'{where}:{lineno}: unknown setting {name!r} (icon, colour, artist)')
            continue
        try:
            ms = parse_time_ms(line)
        except ValueError as e:
            raise SyncError(f'{where}:{lineno}: {e}') from None
        if starts and ms <= starts[-1]:
            raise SyncError(f'{where}:{lineno}: {line} is not after the previous start ({format_time_ms(starts[-1])})')
        if ms >= duration_ms:
            raise SyncError(f'{where}:{lineno}: {line} is past the end of the tune ({format_time_ms(duration_ms)})')
        starts.append(ms)
    if len(starts) > MAX_MARKERS:
        raise SyncError(f'{where}: {len(starts)} start times; at most {MAX_MARKERS}')
    return out


def clean_artist(text):
    """Artist as shown: NFC, whitespace runs collapsed, 'A / B / C' (how tags list several) -> 'A, B, C'."""
    text = ' '.join(unicodedata.normalize('NFC', text).split())
    return ', '.join(part.strip() for part in text.split(' / ') if part.strip())


def fit_bytes(text, limit):
    """text cut to at most `limit` UTF-8 bytes, on a character boundary."""
    return text.encode('utf-8')[:limit].decode('utf-8', errors='ignore')


def parse_markers(text, duration_ms, where):
    """Start times only (see parse_tune_file)."""
    return parse_tune_file(text, duration_ms, where).starts


def marker_file_text(title, starts_ms, today, how='guessed by sync-tunes', icon=None, colour=None):
    lines = [f'# Start time of each play of "{title}" (m:ss.s), one per line, slow to fast.',
             f'# {how[0].upper() + how[1:]} on {today}. Check each speed on the board; fix with ./mark "{title}".']
    lines += [format_time_ms(ms) for ms in starts_ms]
    if icon:
        lines.append(f'icon: {icon}')
    if colour is not None:
        lines.append(f'colour: #{colour:06X}')
    return '\n'.join(lines) + '\n'


def find_marker_files(markers_dir):
    """key -> Path for every markers/*.txt. Two files with the same key is an error."""
    found = {}
    if not markers_dir.is_dir():
        return found
    for p in sorted(markers_dir.glob('*.txt')):
        if p.name in (SETS_FILE, LIBRARY_FILE):
            continue
        key = tune_key(p.stem)
        if key in found:
            raise SyncError(f'two marker files for the same tune: {found[key].name} and {p.name}')
        found[key] = p
    return found


def parse_sets(text, where):
    """markers/sets.txt: one pair per line, `Title A + Title B` (titles as the recordings are named; case and spaces
    don't matter). '#' starts a comment. Returns [(lineno, title_a, title_b)]. A tune may be in one pair only."""
    pairs, seen = [], {}
    for lineno, raw in enumerate(text.splitlines(), 1):
        line = raw.split('#', 1)[0].strip()
        if not line:
            continue
        parts = line.split(' + ')
        if len(parts) != 2 or not parts[0].strip() or not parts[1].strip():
            raise SyncError(f'{where}:{lineno}: write a pair as "Title A + Title B"')
        a, b = parts[0].strip(), parts[1].strip()
        if tune_key(a) == tune_key(b):
            raise SyncError(f'{where}:{lineno}: "{a}" is paired with itself')
        for t in (a, b):
            if tune_key(t) in seen:
                raise SyncError(f'{where}:{lineno}: "{t}" is already in a pair on line {seen[tune_key(t)]}')
            seen[tune_key(t)] = lineno
        pairs.append((lineno, a, b))
    return pairs


def resolve_sets(pairs, titles):
    """titles: the recordings' titles. Returns ({key: partner key} both ways, [pairs still waiting for a
    recording])."""
    have = {tune_key(t) for t in titles}
    partner, waiting = {}, []
    for _, a, b in pairs:
        ka, kb = tune_key(a), tune_key(b)
        if ka in have and kb in have:
            partner[ka], partner[kb] = kb, ka
        else:
            waiting.append((a, b))
    return partner, waiting


def set_plays(a_plays, b_plays):
    """Which plays (0-based) of A and of B a set uses: as many as both have, first with first and last with last
    (the longer tune's extra middle plays are left out); with one shared play, the first of each. Same rule as the
    firmware (logic/program.h)."""
    k = min(a_plays, b_plays)
    pick = lambda n: [n - 1 if j == k - 1 and k > 1 else j for j in range(k)]  # noqa: E731
    return pick(a_plays), pick(b_plays)


# ---------------------------------------------------------------- libraries (one per board)

LIBRARY_FILE = 'library.txt'   # in markers/<library>/: how that library's tunes are made
STRETCHES = ('rubberband', 'atempo')
SPEED_GAP_MS = 2000            # silence between the speeds of a tune made from speeds:


@dataclass
class Library:
    speeds: list                   # percent of the recording's tempo, slowest first; 100 = the recording itself
                                   # ([] = none: the recordings play as they are, with marker files)
    stretch: str = 'rubberband'    # time-stretch that keeps the pitch (listening test 2026-12-03: rubberband)
    name: str = None               # shown in the board's library picker (None: library_title of the folder)


OWN_LIBRARY = 'own'   # --library own: your own tunes, recordings/ + markers/ (the default)


def library_title(name):
    """Default picker name of a library: "My tunes" for your own, else the folder name ("scottish_tunes" ->
    "Scottish tunes")."""
    if name in (None, OWN_LIBRARY):
        return 'My tunes'
    words = re.sub(r'[_-]+', ' ', name).strip()
    return words[:1].upper() + words[1:]


def library_dirs(name):
    """--library NAME -> (recordings dir, markers dir). None or "own" -> the user's own library (recordings/,
    markers/)."""
    if name in (None, OWN_LIBRARY):
        return RECORDINGS, MARKERS
    if not re.fullmatch(r'[A-Za-z0-9_-]+', name) or name == 'not-synced':
        raise SyncError(f'library {name!r}: use the name of a folder in recordings/ (letters, digits, _ and -)')
    rec = RECORDINGS / name
    if not rec.is_dir():
        raise SyncError(f'library {name!r}: no folder {rec.relative_to(ROOT)}')
    return rec, MARKERS / name


def parse_library(text, where):
    """markers/<library>/library.txt:
         speeds: 75 100        percent of the recording's tempo, slowest first (2 to 8 of them, 25..100)
         stretch: rubberband   or atempo (ffmpeg's)
         name: Dad's tunes     shown in the board's library picker (optional)
    '#' starts a comment. With speeds, every recording becomes one tune: each speed in turn, SPEED_GAP_MS apart.
    Without (only a name), the recordings play as they are, with marker files as in your own library."""
    speeds, stretch, title = None, None, None
    for lineno, raw in enumerate(text.splitlines(), 1):
        line = raw.split('#', 1)[0].strip()
        if not line:
            continue
        key = _KEY_RE.match(line)
        if not key:
            raise SyncError(f'{where}:{lineno}: write a setting as "name: value" (speeds, stretch, name)')
        name, value = key.group(1).lower(), key.group(2).strip()
        if name == 'speeds':
            if speeds is not None:
                raise SyncError(f'{where}:{lineno}: speeds given twice')
            try:
                speeds = [int(v.rstrip('%')) for v in value.replace(',', ' ').split()]
            except ValueError:
                raise SyncError(f'{where}:{lineno}: speeds are whole percentages, e.g. "speeds: 75 100"') from None
            if not 2 <= len(speeds) <= MAX_MARKERS:
                raise SyncError(f'{where}:{lineno}: give 2 to {MAX_MARKERS} speeds')
            if any(not 25 <= v <= 100 for v in speeds):
                raise SyncError(f'{where}:{lineno}: each speed must be 25 to 100 (%)')
            if any(b <= a for a, b in zip(speeds, speeds[1:])):
                raise SyncError(f'{where}:{lineno}: speeds go slowest first, each faster than the one before')
        elif name == 'stretch':
            if stretch is not None:
                raise SyncError(f'{where}:{lineno}: stretch given twice')
            if value.lower() not in STRETCHES:
                raise SyncError(f'{where}:{lineno}: stretch is one of {", ".join(STRETCHES)}')
            stretch = value.lower()
        elif name == 'name':
            if title is not None:
                raise SyncError(f'{where}:{lineno}: name given twice')
            if not value or len(value.encode('utf-8')) > MAX_LIBRARY_NAME_BYTES:
                raise SyncError(f'{where}:{lineno}: a name of 1 to {MAX_LIBRARY_NAME_BYTES} bytes')
            title = value
        else:
            raise SyncError(f'{where}:{lineno}: unknown setting {name!r} (speeds, stretch, name)')
    if speeds is None and title is None:
        raise SyncError(f'{where}: no "speeds:" (or "name:") line')
    if stretch is not None and speeds is None:
        raise SyncError(f'{where}: "stretch:" needs "speeds:"')
    return Library(speeds=speeds or [], stretch=stretch or 'rubberband', name=title)


def speed_starts(lengths, sample_rate, gap_ms=SPEED_GAP_MS):
    """Sample counts of each speed's audio -> (start of each speed in ms, total samples), gap_ms of silence between.
    Starts are rounded up so that each lies inside its own speed, never in the gap before it."""
    gap = sample_rate * gap_ms // 1000
    starts, pos = [], 0
    for i, n in enumerate(lengths):
        if i:
            pos += gap
        starts.append(-(-pos * 1000 // sample_rate))
        pos += n
    return starts, pos


def write_new_file(path, text):
    """Create path; raises FileExistsError if it exists. sync-tunes never overwrites a marker file."""
    path.parent.mkdir(parents=True, exist_ok=True)
    with open(path, 'x', encoding='utf-8') as f:
        f.write(text)


# ---------------------------------------------------------------- play-1 start proposal

ENV_STEP_S = 0.05


def loudness_envelope(path):
    """RMS level in dB for each 50 ms of the recording (mono, 8 kHz), via ffmpeg astats."""
    n = int(8000 * ENV_STEP_S)
    af = (f'aformat=channel_layouts=mono,aresample=8000,asetnsamples=n={n}:p=0,'
          'astats=metadata=1:reset=1:measure_overall=RMS_level:measure_perchannel=none,'
          'ametadata=print:key=lavfi.astats.Overall.RMS_level:file=-')
    out = run(['ffmpeg', '-nostdin', '-v', 'error', '-i', str(path), '-af', af, '-f', 'null', '-'])
    env = []
    for m in re.finditer(r'RMS_level=(\S+)', out):
        v = m.group(1)
        env.append(-120.0 if v in ('-inf', 'inf', 'nan') else max(-120.0, float(v)))
    return env


def propose_play1_start(env, step_s=ENV_STEP_S, sustain_s=2.0, active_frac=0.9, below_median_db=15.0,
                        lead_s=0.1):
    """First sustained sound: the first frame that starts a 2 s window which is >= 90 % 'active' (louder than the
    music's median minus 15 dB). Lead-in silence and count-in clicks never fill 90 % of a window. Returns ms, rounded
    to 0.1 s and moved 0.1 s earlier so the first note's attack isn't clipped; None if nothing qualifies."""
    loud = sorted(x for x in env if x > -50.0)
    if not loud:
        return None
    threshold = loud[len(loud) // 2] - below_median_db
    active = [x > threshold for x in env]
    w = max(1, int(round(sustain_s / step_s)))
    need = active_frac * w
    count = sum(active[:w])
    for i in range(0, len(env) - w + 1):
        if i:
            count += active[i + w - 1] - active[i - 1]
        if active[i] and count >= need:
            ms = max(0.0, i * step_s - lead_s) * 1000
            return int(round(ms / 100)) * 100
    return None


# ---------------------------------------------------------------- later plays (tempo changes)
# The plays follow each other without a pause, so they are found by tempo, not loudness: each play is the same tune,
# faster. Measured on the 16 hand-checked marker files (2026-11-26): every real play change was >= 1.26x faster, and
# the changes found are a median 2 s after the hand-set starts (the pick-up into the next play). With that shift: play
# count right for 15 of 16 tunes; 20 of 28 later starts within 2 s, 22 within 3 s, worst 11.4 s. So it is a proposal:
# check each speed on the board and fix a start with ./mark.

ONSET_HOP_S = 256 / 16000      # ffmpeg aspectralstats hop at 16 kHz, window 512
PLAY_WIN_S = 6.0               # rhythm fingerprint window ...
PLAY_STEP_S = 0.5              # ... and step
PLAY_MIN_S = 15.0              # a play is at least this long
PLAY_LEAD_S = 2.0              # move each detected change this much earlier
PLAY_MIN_SPEEDUP = 1.15        # neighbours closer in tempo than this are one play
MAX_PROPOSED_PLAYS = 3


def onset_strength(path):
    """Note-onset strength every ONSET_HOP_S: ffmpeg's spectral flux minus its 1 s running mean, negatives dropped."""
    af = ('aformat=channel_layouts=mono,aresample=16000,aspectralstats=win_size=512:measure=flux,'
          'ametadata=print:key=lavfi.aspectralstats.1.flux:file=-')
    out = run(['ffmpeg', '-nostdin', '-v', 'error', '-i', str(path), '-af', af, '-f', 'null', '-'])
    flux = [float(v) if v not in ('nan', 'inf', '-inf') else 0.0 for v in re.findall(r'flux=(\S+)', out)]
    return novelty(flux)


def novelty(flux, avg_s=0.5):
    w = max(1, int(avg_s / ONSET_HOP_S))
    pre = [0.0]
    for x in flux:
        pre.append(pre[-1] + x)
    out = []
    for i, x in enumerate(flux):
        a, b = max(0, i - w), min(len(flux), i + w + 1)
        out.append(max(0.0, x - (pre[b] - pre[a]) / (b - a)))
    return out


def _autocorr(seg, l0, l1, stride=1):
    mu = sum(seg) / len(seg)
    seg = [x - mu for x in seg]
    e = sum(x * x for x in seg) or 1.0
    n = len(seg)
    return [sum(seg[i] * seg[i + lag] for i in range(n - lag)) / e for lag in range(l0, min(l1, n - 1), stride)]


def rhythm_signatures(o, start_s=0.0, win_s=PLAY_WIN_S, step_s=PLAY_STEP_S, lag_min=0.15, lag_max=1.6):
    """One autocorrelation curve (beat lengths lag_min..lag_max) per window, from start_s on."""
    W, l0, l1 = int(win_s / ONSET_HOP_S), int(lag_min / ONSET_HOP_S), int(lag_max / ONSET_HOP_S)
    first, step = int(start_s / ONSET_HOP_S), max(1, int(step_s / ONSET_HOP_S))
    return [_autocorr(o[a:a + W], l0, l1, 2) for a in range(first, len(o) - W, step)]


def split_segments(sigs, k, min_len):
    """Split the window sequence into k runs (each >= min_len windows) with the least spread around each run's mean
    fingerprint (dynamic programming). Returns (the k-1 boundary indexes, cost)."""
    n = len(sigs)
    if k == 1 or n < k * min_len:
        return [], None
    d = len(sigs[0])
    P, Q = [[0.0] * d], [0.0]
    for v in sigs:
        P.append([a + b for a, b in zip(P[-1], v)])
        Q.append(Q[-1] + sum(x * x for x in v))

    def sse(a, b):
        return (Q[b] - Q[a]) - sum((y - x) ** 2 for x, y in zip(P[a], P[b])) / (b - a)

    INF = float('inf')
    cost = [[INF] * (n + 1) for _ in range(k + 1)]
    back = [[0] * (n + 1) for _ in range(k + 1)]
    cost[0][0] = 0.0
    for j in range(1, k + 1):
        for b in range(j * min_len, n + 1):
            for a in range((j - 1) * min_len, b - min_len + 1):
                if cost[j - 1][a] < INF:
                    c = cost[j - 1][a] + sse(a, b)
                    if c < cost[j][b]:
                        cost[j][b], back[j][b] = c, a
    bounds, b = [], n
    for j in range(k, 0, -1):
        b = back[j][b]
        bounds.append(b)
    return sorted(bounds)[1:], cost[k][n]


def tempo_ratio(o, a_s, b_s, c_s, lag_min=0.15, lag_max=1.6):
    """How much faster [b_s, c_s) is than [a_s, b_s): the time scale that best maps the first stretch's
    autocorrelation onto the second's."""
    l0, l1 = int(lag_min / ONSET_HOP_S), int(lag_max / ONSET_HOP_S)
    h = ONSET_HOP_S
    r1 = _autocorr(o[int(a_s / h):int(b_s / h)], l0, l1)
    r2 = _autocorr(o[int(b_s / h):int(c_s / h)], l0, l1)
    best = (-2.0, 1.0)
    for s100 in range(90, 222, 2):
        s = s100 / 100
        num = d1 = d2 = 0.0
        for j, v in enumerate(r1):
            x = (j + l0) / s - l0
            i = int(x)
            if 0 <= i < len(r2) - 1:
                w = r2[i] + (x - i) * (r2[i + 1] - r2[i])
                num, d1, d2 = num + v * w, d1 + v * v, d2 + w * w
        c = num / ((d1 * d2) ** 0.5 or 1.0)
        if c > best[0]:
            best = (c, s)
    return best[1]


def propose_play_starts(o, play1_ms, max_plays=MAX_PROPOSED_PLAYS):
    """Start of each play in ms (play 1 first): split into max_plays by rhythm, merge neighbours that are not clearly
    faster, split again with that many, move each change PLAY_LEAD_S earlier, round to 0.1 s."""
    start = play1_ms / 1000
    sigs = rhythm_signatures(o, start)
    min_len = int(PLAY_MIN_S / PLAY_STEP_S)
    end = len(o) * ONSET_HOP_S

    def times(k):
        bounds, _ = split_segments(sigs, k, min_len)
        return [start + b * PLAY_STEP_S + PLAY_WIN_S / 2 - PLAY_LEAD_S for b in bounds]

    k = max_plays
    while k > 1:
        t = times(k)
        if len(t) < k - 1:
            k -= 1
            continue
        edges = [start] + t + [end]
        if all(tempo_ratio(o, edges[i], edges[i + 1], edges[i + 2]) >= PLAY_MIN_SPEEDUP for i in range(k - 1)):
            break
        k -= 1
    starts = [start] + (times(k) if k > 1 else [])
    return [int(round(x * 10)) * 100 for x in starts]


# ---------------------------------------------------------------- MP3 frames

_BITRATES_V1_L3 = (0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 0)
_RATES_V1 = (44100, 48000, 32000, 0)
MP3_SAMPLES_PER_FRAME = 1152  # MPEG-1 Layer III


@dataclass
class Mp3Header:
    length: int
    side_info: int
    crc: int
    sample_rate: int
    channels: int
    bitrate_kbps: int


def parse_mp3_header(b):
    """4 header bytes -> Mp3Header for MPEG-1 Layer III, else None."""
    if len(b) < 4 or b[0] != 0xFF or (b[1] & 0xE0) != 0xE0:
        return None
    version, layer = (b[1] >> 3) & 3, (b[1] >> 1) & 3
    if version != 3 or layer != 1:          # 3 = MPEG-1, 1 = Layer III
        return None
    crc = 0 if (b[1] & 1) else 2
    br, sr_i, pad = _BITRATES_V1_L3[b[2] >> 4], _RATES_V1[(b[2] >> 2) & 3], (b[2] >> 1) & 1
    if br == 0 or sr_i == 0:
        return None
    channels = 1 if (b[3] >> 6) == 3 else 2
    return Mp3Header(length=144000 * br // sr_i + pad, side_info=17 if channels == 1 else 32, crc=crc,
                     sample_rate=sr_i, channels=channels, bitrate_kbps=br)


@dataclass
class Mp3Stream:
    sample_rate: int
    channels: int
    bitrate_kbps: int
    delay: int                 # decoded samples to skip at the start (LAME encoder delay + decoder delay)
    total_samples: int         # playable samples
    audio: bytes               # the audio frames only (no ID3, no Info frame): this is the file on the device
    offsets: list = field(default_factory=list)          # byte offset of each frame within `audio`
    main_data_begin: list = field(default_factory=list)  # bit-reservoir back-pointer of each frame
    main_data_len: list = field(default_factory=list)    # bytes of main data each frame carries


def _lame_delay_padding(frame, hdr):
    """Encoder delay and padding from an Info/Xing frame's LAME extension, or None if the frame isn't one."""
    p = 4 + hdr.crc + hdr.side_info
    tag = frame[p:p + 4]
    if tag not in (b'Info', b'Xing'):
        return None
    flags = struct.unpack('>I', frame[p + 4:p + 8])[0]
    q = p + 8 + (4 if flags & 1 else 0) + (4 if flags & 2 else 0) + (100 if flags & 4 else 0) + (4 if flags & 8 else 0)
    ext = frame[q:q + 36]
    if len(ext) < 24:
        raise SyncError('MP3 Info frame has no LAME extension (encoder delay unknown)')
    d = ext[21:24]
    return (d[0] << 4) | (d[1] >> 4), ((d[1] & 0x0F) << 8) | d[2]


def parse_mp3(data):
    """Walk an MPEG-1 Layer III stream written by ffmpeg/LAME: first frame must be the Info frame (gives delay and
    padding), every other frame must be audio of one sample rate / channel count. Trailing ID3v1 is allowed."""
    pos = 0
    if data[:3] == b'ID3':
        size = (data[6] << 21) | (data[7] << 14) | (data[8] << 7) | data[9]
        pos = 10 + size
    hdr = parse_mp3_header(data[pos:pos + 4])
    if hdr is None:
        raise SyncError('not an MPEG-1 Layer III stream')
    lame = _lame_delay_padding(data[pos:pos + hdr.length], hdr)
    if lame is None:
        raise SyncError('MP3 has no Info/LAME frame (encoder delay unknown)')
    enc_delay, enc_padding = lame
    pos += hdr.length
    first = parse_mp3_header(data[pos:pos + 4])
    if first is None:
        raise SyncError('no audio frame after the Info frame')
    start = pos
    s = Mp3Stream(sample_rate=first.sample_rate, channels=first.channels, bitrate_kbps=first.bitrate_kbps,
                  delay=enc_delay + MP3_DECODER_DELAY, total_samples=0, audio=b'')
    while pos < len(data):
        if data[pos:pos + 3] == b'TAG' and len(data) - pos == 128:
            break
        h = parse_mp3_header(data[pos:pos + 4])
        if h is None:
            raise SyncError(f'bad MP3 frame header at byte {pos}')
        if (h.sample_rate, h.channels) != (s.sample_rate, s.channels):
            raise SyncError(f'MP3 format changes at byte {pos}')
        if pos + h.length > len(data):
            raise SyncError(f'truncated MP3 frame at byte {pos}')
        si = data[pos + 4 + h.crc:pos + 4 + h.crc + 2]
        s.offsets.append(pos - start)
        s.main_data_begin.append((si[0] << 1) | (si[1] >> 7))
        s.main_data_len.append(h.length - 4 - h.crc - h.side_info)
        pos += h.length
    s.audio = data[start:pos]
    n = len(s.offsets)
    s.total_samples = n * MP3_SAMPLES_PER_FRAME - s.delay - max(0, enc_padding - MP3_DECODER_DELAY)
    if s.total_samples <= 0:
        raise SyncError('MP3 has no playable samples')
    return s


def decode_start_frame(stream, k):
    """Earliest frame to feed the decoder so that frame k decodes exactly: the frames holding k's bit-reservoir
    bytes, plus one more for the IMDCT overlap with the previous granule. Output of frames before k is discarded."""
    need, have, j = stream.main_data_begin[k], 0, k
    while have < need:
        j -= 1
        if j < 0:
            raise SyncError(f'MP3 frame {k} points before the start of the stream')
        have += stream.main_data_len[j]
    return max(0, j - 1)


def seconds_table(stream):
    """For each second s: (byte offset, frame) where decoding must start so that ANY sample in [s, s+1) can be
    reached exactly (decode from there, discard output up to the target). Timeline: sample t of the tune is decoded
    sample t + delay."""
    spf, sr = MP3_SAMPLES_PER_FRAME, stream.sample_rate
    n_frames = len(stream.offsets)
    table = []
    for s in range(math.ceil(stream.total_samples / sr)):
        first = (s * sr + stream.delay) // spf
        last = min(n_frames - 1, (min((s + 1) * sr, stream.total_samples) - 1 + stream.delay) // spf)
        f = min(decode_start_frame(stream, k) for k in range(first, last + 1))
        table.append((stream.offsets[f], f))
    return table


# ---------------------------------------------------------------- INDEX.BIN

@dataclass
class IndexTune:
    tune_id: int
    title: str
    file_name: str
    sample_rate: int
    channels: int
    total_samples: int
    file_bytes: int
    delay: int
    samples_per_frame: int
    markers_ms: list
    seconds: list            # [(byte offset, frame)] one per second
    icon: int = 0xF001       # FontAwesome codepoint (tools/icons.txt)
    colour: int = 0x6BADFF   # 0xRRGGBB
    partner_id: int = 0      # tune ID of its partner in a set of two (0 = none; v3)
    artist: str = ''         # shown under the title ('' = none; v4)
    image: str = ''          # 8.3 name of its picture on the card ('' = none: the colour icon; v5)


@dataclass
class IndexLibrary:
    name: str                # shown in the library picker
    first: int               # its tunes are first..first+count-1 in the index
    count: int

    @property
    def library_id(self):
        return library_id(self.name)


def library_id(name):
    """Stable ID of a library (FNV-1a of its normalised name, like a tune's); the board remembers it to resume."""
    return fnv1a32(tune_key(name).encode('utf-8')) or 1


def write_index(tunes, version=INDEX_VERSION, libraries=None):
    """Little-endian. Header (16 B) | [v5: library table] | records | CRC32 (zlib) of everything before it.
    v5 library table: u8 count, 3 zero bytes, then per library u32 id, u16 first tune, u16 tune count, u8 name_len,
    3 zero bytes, name (UTF-8). Libraries cover the tunes in order, each at least one tune; libraries=None = one
    library "Tunes" holding them all.
    Record: u32 record_len, u32 tune_id, u32 sample_rate, u32 total_samples, u32 file_bytes, u16 delay,
    u16 samples_per_frame, u16 seconds_count, u8 channels, u8 marker_count, u8 file_name_len, u8 title_len,
    u16 icon (FontAwesome codepoint), u32 colour (0x00RRGGBB), [v3: u32 partner_id], [v4: u8 artist_len, 3 zero
    bytes], file name (ASCII), title (UTF-8), [v4: artist (UTF-8)], u32 marker ms x marker_count,
    {u32 offset, u32 frame} x seconds. (v1 had u16 reserved and no colour.)
    v5 record: as v4 but the byte after artist_len is image_len (then 2 zero bytes), and the image name (ASCII 8.3)
    follows the artist.
    version=2, 3 and 4 only write the old golden test fixtures."""
    record = INDEX_RECORD[version]
    body = b''
    if version >= 5:
        if libraries is None:
            libraries = [IndexLibrary('Tunes', 0, len(tunes))]
        if not 1 <= len(libraries) <= MAX_LIBRARIES:
            raise SyncError(f'{len(libraries)} libraries: the index holds 1 to {MAX_LIBRARIES}')
        at, ids = 0, set()
        body += INDEX_LIBS.pack(len(libraries))
        for lib in libraries:
            name = lib.name.encode('utf-8')
            if lib.first != at or lib.count < 1 or not name or len(name) > MAX_LIBRARY_NAME_BYTES or b'\0' in name:
                raise SyncError(f'library {lib.name!r}: empty, out of order or name too long for the index')
            if lib.library_id in ids:
                raise SyncError(f'library {lib.name!r}: two libraries with the same name')
            ids.add(lib.library_id)
            at += lib.count
            body += INDEX_LIB.pack(lib.library_id, lib.first, lib.count, len(name)) + name
        if at != len(tunes):
            raise SyncError('libraries do not cover every tune')
    elif libraries is not None and len(libraries) > 1:
        raise SyncError(f'index v{version} holds one library')
    for t in tunes:
        name, title = t.file_name.encode('ascii'), t.title.encode('utf-8')
        artist = t.artist.encode('utf-8') if version >= 4 else b''
        image = t.image.encode('ascii') if version >= 5 else b''
        if version < 4 and t.artist:
            raise SyncError(f'{t.title}: index v{version} has no artist')
        if version < 5 and t.image:
            raise SyncError(f'{t.title}: index v{version} has no image')
        if len(image) > 12 or b'/' in image:
            raise SyncError(f'{t.title}: image name {t.image!r} is not an 8.3 name')
        if (len(title) > MAX_TITLE_BYTES or len(name) > 12 or len(t.markers_ms) > MAX_MARKERS
                or len(artist) > MAX_ARTIST_BYTES or b'\0' in title + artist
                or not 0xE000 <= t.icon <= 0xF8FF or not 0 <= t.colour <= 0xFFFFFF):
            raise SyncError(f'{t.title}: title, artist, file name or marker list too long for the index')
        tail = name + title + artist + image + b''.join(struct.pack('<I', m) for m in t.markers_ms)
        tail += b''.join(INDEX_SECOND.pack(off, fr) for off, fr in t.seconds)
        rec_len = record.size + len(tail)
        fields = [rec_len, t.tune_id, t.sample_rate, t.total_samples, t.file_bytes, t.delay, t.samples_per_frame,
                  len(t.seconds), t.channels, len(t.markers_ms), len(name), len(title), t.icon, t.colour]
        fields += [t.partner_id] if version >= 3 else []
        fields += [len(artist)] if version >= 4 else []
        fields += [len(image)] if version >= 5 else []
        body += record.pack(*fields) + tail
    total = INDEX_HEADER.size + len(body) + 4
    data = INDEX_HEADER.pack(INDEX_MAGIC, version, len(tunes), CODEC_MP3, total) + body
    return data + struct.pack('<I', zlib.crc32(data))


def read_index(data):
    """Inverse of write_index: the tunes (used by tests and as a self-check before flashing)."""
    return read_index_full(data)[1]


def read_index_full(data):
    """Inverse of write_index: (libraries, tunes). Before v5: one library "" holding every tune."""
    if len(data) < INDEX_HEADER.size + 4 or zlib.crc32(data[:-4]) != struct.unpack('<I', data[-4:])[0]:
        raise SyncError('index: bad size or CRC')
    magic, version, count, codec, total = INDEX_HEADER.unpack_from(data)
    if magic != INDEX_MAGIC or version not in INDEX_RECORD or codec != CODEC_MP3 or total != len(data):
        raise SyncError('index: bad header')
    record = INDEX_RECORD[version]
    pos, tunes = INDEX_HEADER.size, []
    libraries = [IndexLibrary('', 0, count)]
    if version >= 5:
        (n_lib,) = INDEX_LIBS.unpack_from(data, pos)
        pos += INDEX_LIBS.size
        libraries = []
        for _ in range(n_lib):
            lid, first, n, name_len = INDEX_LIB.unpack_from(data, pos)
            pos += INDEX_LIB.size
            libraries.append(IndexLibrary(data[pos:pos + name_len].decode('utf-8'), first, n))
            pos += name_len
            if lid != libraries[-1].library_id:
                raise SyncError('index: library ID does not match its name')
    for _ in range(count):
        (rec_len, tid, sr, total_samples, file_bytes, delay, spf, n_sec, ch, n_mark, name_len, title_len,
         icon, colour, *extra) = record.unpack_from(data, pos)
        partner = extra[0] if version >= 3 else 0
        artist_len = extra[1] if version >= 4 else 0
        image_len = extra[2] if version >= 5 else 0
        p = pos + record.size
        name = data[p:p + name_len].decode('ascii'); p += name_len
        title = data[p:p + title_len].decode('utf-8'); p += title_len
        artist = data[p:p + artist_len].decode('utf-8'); p += artist_len
        image = data[p:p + image_len].decode('ascii'); p += image_len
        markers = list(struct.unpack_from(f'<{n_mark}I', data, p)); p += 4 * n_mark
        seconds = [INDEX_SECOND.unpack_from(data, p + 8 * i) for i in range(n_sec)]; p += 8 * n_sec
        if p - pos != rec_len:
            raise SyncError('index: record length mismatch')
        tunes.append(IndexTune(tid, title, name, sr, ch, total_samples, file_bytes, delay, spf, markers, seconds,
                               icon, colour, partner, artist, image))
        pos = p
    if pos != len(data) - 4:
        raise SyncError('index: trailing bytes')
    return libraries, tunes


def fixture_libraries(version=INDEX_VERSION):
    """v5 fixture: two libraries, the second holding a tune with the same title as one in the first."""
    return [IndexLibrary('My tunes', 0, 2), IndexLibrary("Dad's tunes", 2, 1)] if version >= 5 else None


def fixture_tunes(version=INDEX_VERSION):
    """Fixed data for tests/host/fixtures/index_v<version>.bin, which the C index parser (components/logic) also
    reads. v3: the two tunes are a set. v4: the first has an artist. v5: libraries (fixture_libraries), a third
    tune "Clare Jig" in the second library (same ID as the first one, different file, an image)."""
    clare, nora = tune_id('Clare Jig'), tune_id('Nóra Chríonna')
    extra = [IndexTune(clare, 'Clare Jig', 'T03.MP3', 32000, 1, 64000, 288 * 2, 1105, 1152, [100],
                       [(0, 0), (144, 1)], icon=0xF001, colour=0xFF6B81, artist='Phil Cunningham',
                       image='I03.IMG')] if version >= 5 else []
    return [
        IndexTune(clare, 'Clare Jig', 'T01.MP3', 32000, 1, 96000, 432 * 2, 1105, 1152,
                  [500, 2000], [(0, 0), (144, 1), (288, 2)], icon=0xF06C, colour=0x2EC4B6,
                  partner_id=nora if version >= 3 else 0, artist='Máirtín O\'Connor' if version >= 4 else ''),
        IndexTune(nora, 'Nóra Chríonna', 'T02.MP3', 32000, 1, 16000, 288, 1105, 1152,
                  [], [(0, 0)], icon=0xF186, colour=0xB388FF, partner_id=clare if version >= 3 else 0,
                  image='I02.IMG' if version >= 5 else ''),
    ] + extra


# ---------------------------------------------------------------- partition and FAT image sizing

def partition_size(csv_path, name):
    """Size in bytes of partition `name`, read with IDF's gen_esp32part (the same parser the build uses)."""
    sys.path.insert(0, str(Path(os.environ['IDF_PATH']) / 'components' / 'partition_table'))
    import gen_esp32part  # noqa: E402  (IDF tool, only importable inside the IDF env)
    gen_esp32part.quiet = True
    with open(csv_path) as f:
        table = gen_esp32part.PartitionTable.from_csv(f.read())
    p = table.find_by_name(name)
    if p is None:
        raise SyncError(f'no partition named {name!r} in {csv_path}')
    return p.size


def fat_data_bytes(part_bytes, sector=SECTOR, fat_count=2, root_entries=ROOT_ENTRIES, sectors_per_cluster=1):
    """Bytes available for file data in a fatfsgen image: total minus boot sector, FATs and root directory."""
    total = part_bytes // sector
    root = math.ceil(root_entries * 32 / sector)
    clusters = (total - 1 - root) // sectors_per_cluster
    fat_bytes = math.ceil((clusters + 2) * 1.5) if clusters < FAT12_MAX_CLUSTERS else (clusters + 2) * 2
    fats = fat_count * math.ceil(fat_bytes / sector)
    return (total - 1 - root - fats) // sectors_per_cluster * sectors_per_cluster * sector


FAT16_MIN_CLUSTERS = 4400   # FatFs: more than 4085 data clusters = FAT16; stay well clear of the edge
FAT16_MAX_CLUSTERS = 65000  # FatFs: at most 65525


def sd_layout(file_sizes, sector=SD_SECTOR):
    """(data clusters, sectors per cluster) of a FAT16 volume just big enough for these files plus 1% (at least
    1 MB): the smallest cluster size that stays inside FAT16."""
    for spc in (1, 2, 4, 8, 16, 32, 64):
        cluster = spc * sector
        need = sum(math.ceil(n / cluster) for n in file_sizes)
        clusters = max(need + max(need // 100, math.ceil((1 << 20) / cluster)), FAT16_MIN_CLUSTERS)
        if clusters <= FAT16_MAX_CLUSTERS:
            return clusters, spc
    raise SyncError(f'{mb(sum(file_sizes))} of tunes is more than a FAT16 volume (2 GB) can hold')


def _dos_name(name):
    base, _, ext = name.upper().partition('.')
    if not (1 <= len(base) <= 8 and len(ext) <= 3 and re.fullmatch(r'[A-Z0-9_]+', base + ext or '_')):
        raise ValueError(f'not an 8.3 name: {name!r}')
    return (base.ljust(8) + ext.ljust(3)).encode('ascii')


def fat16_image(files, clusters, spc, when=None, volume_id=0x54554E45, sector=SD_SECTOR, root_entries=ROOT_ENTRIES):
    """A FAT16 volume (no partition table) holding `files` [(8.3 name, bytes)] in the root directory, each stored
    contiguously. fatfsgen cannot be used for the card: it sizes the FAT from the total sector count, so with
    512-byte sectors (which FatFs needs on an SD card) it stops at about 32 MB."""
    when = when or datetime.datetime.now()
    dos_date = ((when.year - 1980) << 9) | (when.month << 5) | when.day
    dos_time = (when.hour << 11) | (when.minute << 5) | (when.second // 2)
    fat_sectors = math.ceil((clusters + 2) * 2 / sector)
    root_sectors = math.ceil(root_entries * 32 / sector)
    data_start = 1 + 2 * fat_sectors + root_sectors
    total = data_start + clusters * spc
    if len(files) + 1 > root_entries:
        raise SyncError(f'{len(files)} files: the root directory holds {root_entries - 1}')

    boot = bytearray(sector)
    boot[0:3] = b'\xEB\x3C\x90'
    boot[3:11] = b'MSDOS5.0'
    struct.pack_into('<HBHBHHBHHHII', boot, 11, sector, spc, 1, 2, root_entries, total if total < 0x10000 else 0,
                     0xF8, fat_sectors, 63, 255, 0, total if total >= 0x10000 else 0)
    struct.pack_into('<BBBI11s8s', boot, 36, 0x80, 0, 0x29, volume_id, b'TUNES      ', b'FAT16   ')
    boot[510:512] = b'\x55\xAA'

    fat = bytearray(fat_sectors * sector)
    struct.pack_into('<HH', fat, 0, 0xFFF8, 0xFFFF)
    root = bytearray(root_sectors * sector)
    root[0:11] = b'TUNES      '
    root[11] = 0x08                                   # volume label
    struct.pack_into('<HH', root, 22, dos_time, dos_date)
    data = bytearray(clusters * spc * sector)
    cluster_bytes = spc * sector
    nxt = 2
    for i, (name, content) in enumerate(files, 1):
        n = math.ceil(len(content) / cluster_bytes)
        if nxt - 2 + n > clusters:
            raise SyncError('the files do not fit the volume')
        first = nxt if n else 0
        for c in range(nxt, nxt + n):
            struct.pack_into('<H', fat, 2 * c, c + 1 if c < nxt + n - 1 else 0xFFFF)
        off = (nxt - 2) * cluster_bytes
        data[off:off + len(content)] = content
        e = 32 * i
        root[e:e + 11] = _dos_name(name)
        root[e + 11] = 0x20                           # archive
        struct.pack_into('<HHHHHHHI', root, e + 14, dos_time, dos_date, dos_date, 0, dos_time, dos_date, first,
                         len(content))
        nxt += n
    return bytes(boot + fat + fat + root + data)


def on_disk(nbytes, sector=SECTOR):
    return math.ceil(nbytes / sector) * sector


# ---------------------------------------------------------------- helpers

def run(cmd, **kw):
    r = subprocess.run(cmd, capture_output=True, text=True, **kw)
    if r.returncode != 0:
        raise SyncError(f'{Path(cmd[0]).name} failed ({r.returncode}):\n{(r.stderr or r.stdout).strip()[-2000:]}')
    return r.stdout


def run_bytes(cmd):
    """run() for a command whose output is binary."""
    r = subprocess.run(cmd, capture_output=True)
    if r.returncode != 0:
        raise SyncError(f'{Path(cmd[0]).name} failed ({r.returncode}):\n{r.stderr.decode(errors="replace")[-2000:]}')
    return r.stdout


def source_duration_s(path):
    return float(run(['ffprobe', '-v', 'error', '-show_entries', 'format=duration', '-of', 'csv=p=0',
                      str(path)]).strip())


def _encode_path(src, cache_dir, bitrate_kbps, sample_rate):
    settings = f'mp3 cbr {bitrate_kbps}k {sample_rate}Hz {CHANNELS}ch v1'
    h = hashlib.sha256(settings.encode())
    with open(src, 'rb') as f:
        for chunk in iter(lambda: f.read(1 << 20), b''):
            h.update(chunk)
    return cache_dir / f'{h.hexdigest()[:24]}.mp3'


def encode(src, cache_dir, bitrate_kbps=FLASH_BITRATE_KBPS, sample_rate=FLASH_SAMPLE_RATE):
    """recording -> MP3 bytes (cached by content + settings)."""
    out = _encode_path(src, cache_dir, bitrate_kbps, sample_rate)
    if not out.exists():
        cache_dir.mkdir(parents=True, exist_ok=True)
        tmp = out.with_suffix('.tmp.mp3')
        run(['ffmpeg', '-nostdin', '-v', 'error', '-y', '-i', str(src), '-vn', '-ac', str(CHANNELS),
             '-ar', str(sample_rate), '-c:a', 'libmp3lame', '-b:a', f'{bitrate_kbps}k',
             '-id3v2_version', '0', '-write_id3v1', '0', '-map_metadata', '-1', str(tmp)])
        tmp.rename(out)
    return out.read_bytes()


def recording_artist(path):
    """The recording's own artist tag (bought tracks have one, voice memos don't), cleaned up; '' if none."""
    out = run(['ffprobe', '-v', 'error', '-show_entries', 'format_tags=artist', '-of', 'default=nw=1:nk=1',
               str(path)])
    return fit_bytes(clean_artist(out.strip()), MAX_ARTIST_BYTES)


# ---------------------------------------------------------------- tune pictures (INDEX.BIN v5)
# Each tune can show a round picture instead of its colour icon. sync-tunes makes it here, so the board only loads it:
# crop to the centre square, scale to IMAGE_SIZE, cut a smooth circle onto black (the screen is black, so no alpha
# channel is needed) and store it as an LVGL 8 "true colour" image: a 4-byte header, then RGB565 pixels with the two
# bytes of each swapped (the firmware runs LVGL with LV_COLOR_16_SWAP). The thin ring round it is drawn by the board.

IMAGE_SIZE = 96              # px across (user's choice from the preview, 2026-12-05; firmware: PIC_Y slot)
IMAGE_SIZES = (96, 112, 128)
LV_IMG_CF_TRUE_COLOR = 4
IMAGE_CACHE = BUILD / 'images'


def image_source(title, recording, markers_dir):
    """Where a tune's picture comes from: markers/<lib>/<title>.<ext> (yours, tracked in git), then
    <title>.<ext> next to the recording, then the cover art inside the recording (bought tracks have one).
    The path to give make_image, or None (the board shows the colour icon)."""
    key = tune_key(title)
    for d in (markers_dir, recording.parent):
        if d.is_dir():
            for p in sorted(d.iterdir()):
                if p.is_file() and p.suffix.lower() in IMAGE_EXTS and tune_key(tune_title(p.stem)) == key:
                    return p
    return recording if embedded_art(recording) else None


def embedded_art(path):
    """True if the recording carries a picture (an attached_pic video stream). False if ffprobe can't read it."""
    try:
        out = run(['ffprobe', '-v', 'error', '-select_streams', 'v', '-show_entries',
                   'stream_disposition=attached_pic', '-of', 'csv=p=0', str(path)])
    except (SyncError, OSError):
        return False
    return '1' in out.split()


def circle_coverage(size, sub=4):
    """For each pixel of a size x size square, how much of it (0..1) lies inside the inscribed circle: sub x sub
    samples per pixel, so the edge is smooth. Row-major list."""
    r2, c = (size / 2) ** 2, size / 2
    cov = []
    for y in range(size):
        for x in range(size):
            n = 0
            for j in range(sub):
                dy = y + (j + 0.5) / sub - c
                for i in range(sub):
                    dx = x + (i + 0.5) / sub - c
                    n += dx * dx + dy * dy <= r2
            cov.append(n / (sub * sub))
    return cov


def lvgl_image(rgb, size):
    """size x size RGB888 bytes -> LVGL 8 true-colour image (header + byte-swapped RGB565), cut to a circle on
    black. Also returns the RGB888 the board will show (for the preview)."""
    if len(rgb) != size * size * 3:
        raise SyncError(f'picture: expected {size * size * 3} bytes of RGB, got {len(rgb)}')
    header = struct.pack('<I', LV_IMG_CF_TRUE_COLOR | (size << 10) | (size << 21))
    out, shown = bytearray(header), bytearray()
    for k, a in enumerate(circle_coverage(size)):
        r, g, b = (round(v * a) for v in rgb[3 * k:3 * k + 3])
        v = ((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3)
        out += struct.pack('>H', v)   # LV_COLOR_16_SWAP: high byte first
        shown += bytes(((v >> 11) * 255 // 31, (v >> 5 & 63) * 255 // 63, (v & 31) * 255 // 31))
    return bytes(out), bytes(shown)


def make_image(src, size=IMAGE_SIZE, cache_dir=IMAGE_CACHE):
    """Picture file or recording with cover art -> (LVGL image bytes, RGB888 as shown). Cached by content + size."""
    out = cache_dir / f'{file_digest(src)}-{size}.img'
    shown_path = out.with_suffix('.rgb')
    if not (out.exists() and shown_path.exists()):
        cache_dir.mkdir(parents=True, exist_ok=True)
        rgb = run_bytes(['ffmpeg', '-nostdin', '-v', 'error', '-i', str(src), '-an', '-frames:v', '1',
                         '-vf', f"crop='min(iw,ih)':'min(iw,ih)',scale={size}:{size}:flags=lanczos",
                         '-f', 'rawvideo', '-pix_fmt', 'rgb24', '-'])
        img, shown = lvgl_image(rgb, size)
        tmp = out.with_suffix('.tmp')
        tmp.write_bytes(img)
        tmp.rename(out)
        shown_path.write_bytes(shown)
    return out.read_bytes(), shown_path.read_bytes()


def png_bytes(rgb, w, h):
    """RGB888 -> a PNG file (for the preview page; standard library only)."""
    def chunk(kind, data):
        return struct.pack('>I', len(data)) + kind + data + struct.pack('>I', zlib.crc32(kind + data))
    raw = b''.join(b'\0' + rgb[y * w * 3:(y + 1) * w * 3] for y in range(h))
    return (b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', w, h, 8, 2, 0, 0, 0))
            + chunk(b'IDAT', zlib.compress(raw, 9)) + chunk(b'IEND', b''))


def wav_frames(path):
    """Number of sample frames in a WAV file (any sample format: walks the RIFF chunks)."""
    data = path.read_bytes()
    if data[:4] != b'RIFF' or data[8:12] != b'WAVE':
        raise SyncError(f'{path.name}: not a WAV file')
    pos, block = 12, None
    while pos + 8 <= len(data):
        cid, size = data[pos:pos + 4], struct.unpack_from('<I', data, pos + 4)[0]
        if cid == b'fmt ':
            block = struct.unpack_from('<H', data, pos + 8 + 12)[0]
        elif cid == b'data':
            if not block:
                break
            return min(size, len(data) - pos - 8) // block
        pos += 8 + size + (size & 1)
    raise SyncError(f'{path.name}: WAV without fmt/data')


def stretch_wav(src, dst, percent, how):
    """src WAV -> dst WAV at `percent` of the tempo, same pitch."""
    if how == 'rubberband':
        if not shutil.which('rubberband'):
            raise SyncError('rubberband not found: brew install rubberband (or "stretch: atempo" in library.txt)')
        run(['rubberband', '-3', '-q', '-T', f'{percent / 100:.6f}', str(src), str(dst)])
    else:
        run(['ffmpeg', '-nostdin', '-v', 'error', '-y', '-i', str(src), '-af', f'atempo={percent / 100:.6f}',
             '-c:a', 'pcm_f32le', str(dst)])


def file_digest(path):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        for chunk in iter(lambda: f.read(1 << 20), b''):
            h.update(chunk)
    return h.hexdigest()


def decode_base(src, dst, sample_rate):
    """recording -> float WAV at 100 %, turned down 1 dB (see encode_speeds)."""
    run(['ffmpeg', '-nostdin', '-v', 'error', '-y', '-i', str(src), '-vn', '-ac', str(CHANNELS),
         '-ar', str(sample_rate), '-af', 'volume=-1dB', '-c:a', 'pcm_f32le', str(dst)])


def _stretch_paths(digest, percent, how, sample_rate, cache_dir):
    key = hashlib.sha256(f'stretch {percent} {how} -1dB {sample_rate}Hz {CHANNELS}ch flac16 v1 {digest}'
                         .encode()).hexdigest()[:24]
    return cache_dir / f'{key}.flac', cache_dir / f'{key}.json'


def stretched(src, digest, percent, how, sample_rate, cache_dir):
    """One speed of a recording, time-stretched -> (16-bit FLAC in the cache, sample frames). Cached per speed, so
    adding a speed to library.txt only stretches that one. 16 bits is far below what 96 kbps MP3 can carry."""
    out, meta = _stretch_paths(digest, percent, how, sample_rate, cache_dir)
    if not (out.exists() and meta.exists()):
        cache_dir.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory() as d:
            base, part = Path(d) / 'speed100.wav', Path(d) / f'speed{percent}.wav'
            decode_base(src, base, sample_rate)
            stretch_wav(base, part, percent, how)
            frames = wav_frames(part)
            tmp = out.with_suffix('.tmp.flac')
            run(['ffmpeg', '-nostdin', '-v', 'error', '-y', '-i', str(part), '-c:a', 'flac', '-sample_fmt', 's16',
                 str(tmp)])
            meta.write_text(json.dumps({'frames': frames}))
            tmp.rename(out)
    return out, json.loads(meta.read_text())['frames']


def _speeds_paths(digest, library, cache_dir, bitrate_kbps, sample_rate):
    settings = (f'speeds {library.speeds} {library.stretch} gap {SPEED_GAP_MS} -1dB '
                f'mp3 cbr {bitrate_kbps}k {sample_rate}Hz {CHANNELS}ch v2 {digest}')
    key = hashlib.sha256(settings.encode()).hexdigest()[:24]
    return cache_dir / f'{key}.mp3', cache_dir / f'{key}.json'


def prepare_speeds(srcs, library, cache_dir, bitrate_kbps, sample_rate, workers=None):
    """Fill the cache for encode_speeds, several recordings at once (one process per core: Rubber Band uses one).
    Stretches first, longest first, then the MP3s. Prints one line per finished job."""
    from concurrent.futures import ThreadPoolExecutor, as_completed
    workers = workers or os.cpu_count() or 4
    todo = []
    for src in srcs:
        digest = file_digest(src)
        if not all(p.exists() for p in _speeds_paths(digest, library, cache_dir, bitrate_kbps, sample_rate)):
            todo.append((src, digest))
    stretches = [(src, digest, pct) for src, digest in todo for pct in library.speeds if pct != 100
                 and not all(p.exists() for p in _stretch_paths(digest, pct, library.stretch, sample_rate, cache_dir))]
    stretches.sort(key=lambda j: -j[0].stat().st_size * 100 / j[2])
    with ThreadPoolExecutor(workers) as pool:
        for what, jobs in (('stretched', [(stretched, (s, g, p, library.stretch, sample_rate, cache_dir),
                                           f'"{tune_title(s.stem)}" to {p} %') for s, g, p in stretches]),
                           ('encoded', [(encode_speeds, (s, library, cache_dir, bitrate_kbps, sample_rate),
                                         f'"{tune_title(s.stem)}"') for s, _ in todo])):
            if not jobs:
                continue
            started = time.monotonic()
            futures = {pool.submit(fn, *args): label for fn, args, label in jobs}
            try:
                for n, f in enumerate(as_completed(futures), 1):
                    f.result()
                    print(f'  {what} {futures[f]} ({n}/{len(jobs)}, {time.monotonic() - started:.0f} s)', flush=True)
            except BaseException:
                for f in futures:
                    f.cancel()
                raise


def cache_in_use(cache_dir):
    """Every cache file some library still needs, as things stand now: each library (recordings/ and its folders,
    not-synced excepted) x both targets (SD card, built-in flash) x its current speeds. Raises SyncError if a
    library.txt can't be read, so nothing is pruned on a guess."""
    keep = set()
    libraries = [(RECORDINGS, MARKERS)] + [(d, MARKERS / d.name) for d in sorted(RECORDINGS.iterdir())
                                           if d.is_dir() and d.name != 'not-synced']
    for rec_dir, markers_dir in libraries:
        lib_file = markers_dir / LIBRARY_FILE
        library = (parse_library(lib_file.read_text(encoding='utf-8'), str(lib_file.relative_to(ROOT)))
                   if lib_file.exists() else None)
        library = library if library and library.speeds else None   # a library.txt with only a name: no speeds
        for src in sorted(rec_dir.iterdir()):
            if not (src.is_file() and src.suffix.lower() in RECORDING_EXTS):
                continue
            digest = file_digest(src) if library else None
            for kbps, rate in ((SD_BITRATE_KBPS, SD_SAMPLE_RATE), (FLASH_BITRATE_KBPS, FLASH_SAMPLE_RATE)):
                if library:
                    keep.update(_speeds_paths(digest, library, cache_dir, kbps, rate))
                    for pct in library.speeds:
                        keep.update(_stretch_paths(digest, pct, library.stretch, rate, cache_dir))
                else:
                    keep.add(_encode_path(src, cache_dir, kbps, rate))
    return keep


def prune_cache(cache_dir):
    """Delete the cache files no library uses any more (old speeds, changed or removed recordings, unfinished
    files). Only ever touches files directly inside build-tunes/cache: never recordings/ or markers/.
    Returns (files removed, bytes freed)."""
    if not cache_dir.is_dir():
        return 0, 0
    keep = {p.resolve() for p in cache_in_use(cache_dir)}
    root = cache_dir.resolve()
    removed, freed = 0, 0
    for p in cache_dir.iterdir():
        p = p.resolve()
        if p.parent != root or not p.is_file() or p in keep:
            continue
        freed += p.stat().st_size
        p.unlink()
        removed += 1
    return removed, freed


def encode_speeds(src, library, cache_dir, bitrate_kbps, sample_rate):
    """recording -> (MP3 bytes, start of each speed in ms): every speed in library.speeds in turn, slowest first,
    SPEED_GAP_MS of silence between. Cached by content + settings (the starts in a .json next to the MP3); each
    stretched speed is cached on its own too (stretched). prepare_speeds fills the cache in parallel.
    Everything is turned down 1 dB first: time-stretching (and MP3) can push a loud master's peaks past full scale."""
    digest = file_digest(src)
    out, meta = _speeds_paths(digest, library, cache_dir, bitrate_kbps, sample_rate)
    if not (out.exists() and meta.exists()):
        cache_dir.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory() as d:
            d = Path(d)
            parts, lengths = [], []
            for pct in library.speeds:
                if pct == 100:
                    part = d / 'speed100.wav'
                    decode_base(src, part, sample_rate)
                    n = wav_frames(part)
                else:
                    part, n = stretched(src, digest, pct, library.stretch, sample_rate, cache_dir)
                parts.append(part)
                lengths.append(n)
            gap_s = f'{SPEED_GAP_MS / 1000:g}'
            cmd = ['ffmpeg', '-nostdin', '-v', 'error', '-y']
            for i, part in enumerate(parts):
                if i:
                    cmd += ['-f', 'lavfi', '-t', gap_s, '-i', f'anullsrc=r={sample_rate}:cl=mono']
                cmd += ['-i', str(part)]
            n_inputs = 2 * len(parts) - 1
            labels = ''.join(f'[{i}:a]' for i in range(n_inputs))
            tmp = out.with_suffix('.tmp.mp3')
            run(cmd + ['-filter_complex', f'{labels}concat=n={n_inputs}:v=0:a=1[out]', '-map', '[out]',
                       '-ac', str(CHANNELS), '-ar', str(sample_rate), '-c:a', 'libmp3lame',
                       '-b:a', f'{bitrate_kbps}k', '-id3v2_version', '0', '-write_id3v1', '0', '-map_metadata', '-1',
                       str(tmp)])
            meta.write_text(json.dumps({'lengths': lengths}))
            tmp.rename(out)
    lengths = json.loads(meta.read_text())['lengths']
    starts, total = speed_starts(lengths, sample_rate)
    return out.read_bytes(), starts, total


@dataclass
class Tune:
    src: Path
    title: str
    tune_id: int
    stream: Mp3Stream = None
    markers_ms: list = None
    icon: str = DEFAULT_ICON
    colour: int = None
    marker_file: Path = None
    partner_id: int = 0
    artist: str = ''
    image_src: Path = None   # its picture (image_source), or None: the colour icon


def scan(recordings_dir):
    if not recordings_dir.is_dir():
        raise SyncError(f'{recordings_dir} not found')
    tunes, ignored = [], []
    for p in sorted(recordings_dir.iterdir()):
        if p.is_file() and p.suffix.lower() in RECORDING_EXTS:
            title = tune_title(p.stem)
            if not title:
                raise SyncError(f'{p.name}: empty title')
            if '/' in title:
                raise SyncError(f'{p.name}: "/" not allowed in a title')
            tunes.append(Tune(src=p, title=title, tune_id=tune_id(title)))
        elif p.is_file() and not p.name.startswith('.') and p.suffix.lower() not in IMAGE_EXTS:
            ignored.append(p.name)
    seen = {}
    for t in tunes:
        if t.tune_id in seen:
            raise SyncError(f'"{t.title}" and "{seen[t.tune_id]}" give the same tune ID; rename one')
        if t.tune_id == 0:
            raise SyncError(f'"{t.title}": tune ID is 0 (reserved); rename it')
        seen[t.tune_id] = t.title
    tunes.sort(key=lambda t: tune_key(t.title))
    return tunes, ignored


def mb(n):
    return f'{n / 1e6:.2f} MB'


def minutes_at_bitrate(nbytes, kbps):
    return nbytes / (kbps * 1000 / 8) / 60


def write_card(image, tune_count, wipe):
    """Write a FAT image to the board's SD card through the running firmware (tools/board_link.py); see step 5."""
    import monitor  # pyserial: only inside the IDF env
    import board_link as bl
    link = bl.Link(monitor)
    try:
        port = link.open()
        inf = link.info()
        if inf.version != bl.VERSION:
            raise SyncError(f'board firmware speaks link version {inf.version}, this script {bl.VERSION}: run ./flash')
        if not inf.card_sectors:
            raise SyncError('the board found no SD card. To use the built-in storage instead: ./sync-tunes --built-in')
        card = inf.card_sectors * bl.SECTOR
        if len(image) > card:
            raise SyncError(f'tunes need {mb(len(image))}, the SD card holds {mb(card)}')
        if inf.mode == bl.MODE_PLAYER and inf.source != 2 and not wipe:
            raise SyncError('the SD card does not hold tunes yet (a new card, or the last sync was interrupted). '
                            'Writing ERASES EVERYTHING on it. If that is OK: ./sync-tunes --wipe-card')
        print(f'sync-tunes: writing {mb(len(image))} to the SD card ({mb(card)}) via {port}. '
              'The board shows "Syncing tunes"; keep the cable in.')
        if inf.mode != bl.MODE_SYNC:
            link.restart_into('B', 'b', bl.MODE_SYNC)
        tty = sys.stdout.isatty()
        last = [-1]

        def progress(done, total, secs):
            pct = done * 100 // total
            if pct != last[0] and (tty or pct % 10 == 0):
                last[0] = pct
                rate = done * bl.SECTOR / max(secs, 1e-3) / 1e6
                print(f'{chr(13) if tty else ""}  {pct:3d}%  {mb(done * bl.SECTOR)}  {rate:.2f} MB/s',
                      end='' if tty and pct < 100 else '\n', flush=True)

        secs = bl.write_image(link, image, progress)
        inf = link.restart_into('X', 'x', bl.MODE_PLAYER)
        end = time.time() + 10   # the player loads the index a moment after the board answers
        while inf.tune_count != tune_count and time.time() < end:
            time.sleep(0.5)
            inf = link.info()
        print(f'sync-tunes: written and read back in {secs:.0f} s; the board now plays {inf.tune_count} tunes from '
              f'the {bl.SOURCES.get(inf.source, "?")}')
        if inf.source != 2 or inf.tune_count != tune_count:
            raise SyncError(f'expected {tune_count} tunes from the SD card. Run ./sync-tunes again')
        return card
    except bl.LinkError as e:
        raise SyncError(f'{e}. Nothing is lost: run ./sync-tunes again (until then the board plays its built-in '
                        'tunes)') from None
    finally:
        link.close()


# ---------------------------------------------------------------- main

@dataclass
class LoadedLibrary:
    name: str                # as given to --library ("own": your own tunes)
    title: str               # shown in the board's library picker
    tunes: list
    rel_markers: Path
    new_markers: list
    orphans: list
    pairs: list
    waiting: list
    by_key: dict


def load_library(name, kbps, rate, icons):
    """Steps 1-2b for one library: encode its recordings, read (or guess) their markers, icons, colours, artists,
    and pair its sets."""
    recordings, markers = library_dirs(name)
    rel_markers = markers.relative_to(ROOT)
    library_path = markers / LIBRARY_FILE
    cfg = (parse_library(library_path.read_text(encoding='utf-8'), f'{rel_markers}/{LIBRARY_FILE}')
           if library_path.exists() else None)
    library = cfg if cfg and cfg.speeds else None   # speeds: each recording becomes slow + ... + full speed
    title = cfg.name if cfg and cfg.name else library_title(name)
    if name != OWN_LIBRARY:
        print(f'sync-tunes: library "{name}" ({recordings.relative_to(ROOT)}/, shown as "{title}")'
              + (f': speeds {", ".join(f"{v} %" for v in library.speeds)} ({library.stretch})' if library else ''))
    tunes, ignored = scan(recordings)
    if not tunes:
        raise SyncError(f'no {"/".join(RECORDING_EXTS)} files in {recordings}')
    for name in ignored:
        print(f'note: ignoring {name} (not {"/".join(RECORDING_EXTS)})')

    # 1. encode + parse (a library with speeds: each speed in turn, so the play starts are known exactly)
    if library:
        prepare_speeds([t.src for t in tunes], library, BUILD / 'cache', kbps, rate)
    for t in tunes:
        if library:
            audio, t.markers_ms, want = encode_speeds(t.src, library, BUILD / 'cache', kbps, rate)
            t.stream = parse_mp3(audio)
        else:
            t.stream = parse_mp3(encode(t.src, BUILD / 'cache', kbps, rate))
            want = round(source_duration_s(t.src) * rate)
        if (t.stream.sample_rate, t.stream.channels, t.stream.bitrate_kbps) != (rate, CHANNELS, kbps):
            raise SyncError(f'{t.title}: encoder produced an unexpected format')
        if abs(want - t.stream.total_samples) > 0.05 * rate:
            raise SyncError(f'{t.title}: duration {t.stream.total_samples / rate:.3f} s after encoding vs '
                            f'{want / rate:.3f} s expected')

    # 2. markers, icon, colour, artist
    marker_files = find_marker_files(markers)
    keys = {tune_key(t.title) for t in tunes}
    today = datetime.date.today().isoformat()
    new_markers = []
    for t in tunes:
        key = tune_key(t.title)
        duration_ms = t.stream.total_samples * 1000 // rate
        if key in marker_files:
            t.marker_file = marker_files[key]
            where = f'{rel_markers}/{t.marker_file.name}'
            tf = parse_tune_file(t.marker_file.read_text(encoding='utf-8'), duration_ms, where, icons)
            if library and tf.starts:
                raise SyncError(f'{where}: start times come from "speeds:" in {rel_markers}/{LIBRARY_FILE}; '
                                'in this library a tune\'s file can only set icon, colour and artist')
            if not library:
                t.markers_ms = tf.starts
            t.icon = tf.icon or DEFAULT_ICON
            t.colour = tf.colour
            t.artist = tf.artist if tf.artist is not None else recording_artist(t.src)
            continue
        t.artist = recording_artist(t.src)
        if library:
            continue
        t.markers_ms = []
        play1 = propose_play1_start(loudness_envelope(t.src))
        if play1 is None:
            print(f'markers: "{t.title}": no sustained sound found; it will play from 0:00 (set starts: ./mark)')
            continue
        print(f'markers: "{t.title}": new recording, finding where each play starts...', flush=True)
        starts = [ms for ms in propose_play_starts(onset_strength(t.src), play1) if ms < duration_ms]
        path = markers / f'{t.title}.txt'
        write_new_file(path, marker_file_text(t.title, starts, today))
        t.marker_file, t.markers_ms = path, starts
        new_markers.append(t)
    orphans = sorted(p.name for k, p in marker_files.items() if k not in keys)
    for t in tunes:
        t.image_src = image_source(t.title, t.src, markers)

    # 2b. sets of two (markers/sets.txt)
    sets_path = markers / SETS_FILE
    pairs = (parse_sets(sets_path.read_text(encoding='utf-8'), f'{rel_markers}/{SETS_FILE}')
             if sets_path.exists() else [])
    partner, waiting = resolve_sets(pairs, [t.title for t in tunes])
    by_key = {tune_key(t.title): t for t in tunes}
    for t in tunes:
        if tune_key(t.title) in partner:
            t.partner_id = by_key[partner[tune_key(t.title)]].tune_id

    return LoadedLibrary(name, title, tunes, rel_markers, new_markers, orphans, pairs, waiting, by_key)


def new_library(name):
    """--new-library NAME: recordings/NAME/ and markers/NAME/library.txt (a template), nothing else."""
    if name == OWN_LIBRARY:
        raise SyncError(f'"{OWN_LIBRARY}" is your own library (recordings/, markers/)')
    if not re.fullmatch(r'[A-Za-z0-9_-]+', name) or name == 'not-synced':
        raise SyncError(f'library {name!r}: use letters, digits, _ and - (it becomes a folder name)')
    rec, markers = RECORDINGS / name, MARKERS / name
    lib_file = markers / LIBRARY_FILE
    if lib_file.exists():
        raise SyncError(f'{lib_file.relative_to(ROOT)} already exists: nothing changed')
    rec.mkdir(parents=True, exist_ok=True)
    markers.mkdir(parents=True, exist_ok=True)
    lib_file.write_text(f'''# Library "{name}": ./sync-tunes --library {name} (several: --library own --library {name})
# Its recordings go in recordings/{name}/ (file name = title), markers and sets.txt in this folder.
# name: what the board's library picker shows.
name: {library_title(name)}
# speeds: each recording becomes one tune played at each speed in turn (percent of its tempo, slowest first),
# made with Rubber Band. Without it, the recordings play as they are and their play starts go in marker files.
# speeds: 60 75 100
''', encoding='utf-8')
    print(f'sync-tunes: made {rec.relative_to(ROOT)}/ and {lib_file.relative_to(ROOT)}. Put the recordings in, check '
          f'the name (and speeds) in {LIBRARY_FILE}, then: ./sync-tunes --library {name}')
    return 0


PIC_Y = -74   # firmware/s3/main/ui.c PIC_Y: centre of the picture slot (y from the screen centre, down = +)
# ui.c layout_stack: the column under the picture (line heights of the board's fonts: 20 px text, 14 px, 40 px time)
TITLE_TOP, GAP_ARTIST, GAP_TIME, GAP_SUB, STACK_BOTTOM = -8, 2, 14, 6, 116
LINE_TEXT, LINE_SMALL, LINE_TIME = 25, 18, 29


def image_centre_y(size):
    """Where the board puts a picture: centred in the slot at PIC_Y, whatever its size. Same as ui.c."""
    return PIC_Y


def layout_stack(lines, artist):
    """ui.c layout_stack: centre y of the title, artist, time and speed name for a title of `lines` lines."""
    lines = max(1, min(2, lines))
    below = TITLE_TOP + lines * LINE_TEXT + (GAP_ARTIST + LINE_SMALL if artist else 0)
    gap, over = GAP_TIME, below + GAP_TIME + LINE_TIME + GAP_SUB + LINE_SMALL - STACK_BOTTOM
    if over > 0:
        g = min(over, GAP_TIME - 4)
        gap, over = gap - g, over - g
    over = max(over, 0)
    return (TITLE_TOP + lines * LINE_TEXT // 2 - over, TITLE_TOP + lines * LINE_TEXT + GAP_ARTIST + LINE_SMALL // 2 - over,
            below + gap + LINE_TIME // 2 - over, below + gap + LINE_TIME + GAP_SUB + LINE_SMALL // 2 - over)


def write_preview(libs, out_dir):
    """--preview-images: a page with each tune that has a picture, on a mock of the 360 px round screen, once per
    size in IMAGE_SIZES, as the board will show it (RGB565, circle on black). Returns the page's path."""
    import html
    out_dir.mkdir(parents=True, exist_ok=True)
    for old in out_dir.glob('*.png'):
        old.unlink()
    rows = []
    for lib in libs:
        for t in lib.tunes:
            if not t.image_src:
                continue
            for size in IMAGE_SIZES:
                _, shown = make_image(t.image_src, size)
                (out_dir / f'{t.tune_id:08x}-{size}.png').write_bytes(png_bytes(shown, size, size))
            rows.append((lib, t))
    if not rows:
        raise SyncError('no tune has a picture: put <title>.jpg or .png in markers/<library>/ (or next to the '
                        'recording), or use recordings with cover art')
    colour_of = {id(t): t.colour if t.colour is not None else default_colour(t.title) for _, t in rows}

    def screen(lib, t, size):
        cy = 180 + image_centre_y(size)
        col = f'#{colour_of[id(t)]:06X}'
        lines = 1 if len(t.title) <= 26 else 2   # roughly where the board's 20 px font wraps at 280 px
        ty, ay, my, sy = layout_stack(lines, bool(t.artist))
        reach = 180 - (cy - size // 2 - 4)   # how far the ring round the picture reaches from the centre
        warn = (f'<div class="warn">ring {reach} px from the centre: overlaps the timeline ring (170)</div>'
                if reach > 168 else
                f'<div class="warn">reaches the battery icon (shown only on battery)</div>' if reach > 150 else '')
        artist = (f'<div class="artist" style="top:{180 + ay - LINE_SMALL // 2}px">{html.escape(t.artist)}</div>'
                  if t.artist else '')
        return f'''<figure><div class="scr">
<svg width="360" height="360" class="ring"><circle cx="180" cy="180" r="173" fill="none" stroke="#262626"
 stroke-width="6"/><path d="M180 7 A173 173 0 0 1 329.8 266.5" fill="none" stroke="#4C8DFF" stroke-width="6"
 stroke-linecap="round"/></svg>
<div class="batt" style="top:{180 - 157 - 6}px"></div>
<img src="{t.tune_id:08x}-{size}.png" width="{size}" height="{size}" style="left:{180 - size // 2}px;top:{cy - size // 2}px">
<div class="pic-ring" style="left:{180 - size // 2 - 4}px;top:{cy - size // 2 - 4}px;width:{size + 4}px;height:{size + 4}px;border-color:{col}"></div>
<div class="title" style="top:{180 + ty - lines * LINE_TEXT // 2}px">{html.escape(t.title)}</div>{artist}
<div class="time" style="top:{180 + my - LINE_TIME // 2 - 6}px">1:23</div>
<div class="sub" style="top:{180 + sy - LINE_SMALL // 2}px">Slow</div>
<div class="auto" style="top:{180 + 130 - 10}px">&#x23ED;</div>
</div><figcaption>{size} px{" (now)" if size == IMAGE_SIZE else ""}</figcaption>{warn}</figure>'''

    sections = []
    for size in IMAGE_SIZES:
        cards = ''.join(screen(lib, t, size) for lib, t in rows)
        sections.append(f'<h2>{size} px</h2><div class="grid">{cards}</div>')
    page = out_dir / 'index.html'
    page.write_text(f'''<!doctype html><meta charset="utf-8"><title>Tune pictures: preview</title>
<style>
body{{background:#111;color:#ddd;font:15px/1.4 -apple-system,Helvetica,Arial,sans-serif;margin:24px}}
h1{{font-size:20px}} h2{{font-size:17px;margin-top:32px}} .note{{max-width:760px;color:#aaa}}
.grid{{display:flex;flex-wrap:wrap;gap:20px}} figure{{margin:0}} figcaption,.warn{{font-size:13px;color:#999;text-align:center}}
.warn{{color:#e9a}}
.scr{{position:relative;width:360px;height:360px;border-radius:50%;background:#000;overflow:hidden;
 font-family:Montserrat,-apple-system,Helvetica,Arial,sans-serif}}
.scr>*{{position:absolute}} .ring{{left:0;top:0}}
.pic-ring{{border:2px solid;border-radius:50%}}
.batt{{left:168px;width:22px;height:12px;border:1px solid #6A6A6A;border-radius:3px;opacity:.6}}
.title{{left:40px;width:280px;text-align:center;font-size:20px;color:#F2F2F2;line-height:25px}}
.artist{{left:40px;width:280px;text-align:center;font-size:14px;color:#8C8C8C;line-height:18px;white-space:nowrap;
 overflow:hidden;text-overflow:ellipsis}}
.time{{left:0;width:360px;text-align:center;font-size:40px;color:#F2F2F2;line-height:40px;font-weight:500}}
.sub{{left:0;width:360px;text-align:center;font-size:14px;color:#4C8DFF}}
.auto{{left:0;width:360px;text-align:center;font-size:20px;color:#5A5A5A}}
</style>
<h1>Tune pictures on the board's screen</h1>
<p class="note">Each picture as the board will show it (cut to a circle on black, RGB565 colours), at actual size
(360 px = the screen), with a thin ring in the tune's colour. The picture sits where the colour icon is now, so the
title, time and speed name don't move. Pause bars (while paused) will go on top of the picture. Pick a size; the
board takes whatever size sync-tunes makes (IMAGE_SIZE in tools/sync_tunes.py, now {IMAGE_SIZE}).</p>
{"".join(sections)}
''', encoding='utf-8')
    return page


def report_library(lib):
    """Markers guessed, marker files without a recording, and sets: for one library."""
    if lib.new_markers:
        print(f'\nmarkers: new recordings got their play starts guessed (written to {lib.rel_markers}/). On the board, '
              'tap each speed on the ring and listen; if one starts in the wrong place: ./mark "<title>", then '
              './sync-tunes')
        for t in lib.new_markers:
            print(f'  {", ".join(format_time_ms(m) for m in t.markers_ms):<24} {t.title}')
    if lib.orphans:
        print(f'\nmarkers: no recording for: {", ".join(lib.orphans)} ({lib.rel_markers}/)')
    if lib.pairs:
        print(f'\nsets: {len(lib.pairs) - len(lib.waiting)} of {len(lib.pairs)} pairs ready '
              f'({lib.rel_markers}/{SETS_FILE})')
        for _, a, b in lib.pairs:
            ta, tb = lib.by_key.get(tune_key(a)), lib.by_key.get(tune_key(b))
            if ta and tb:
                na, nb = max(1, len(ta.markers_ms)), max(1, len(tb.markers_ms))
                note = ''
                if na != nb:
                    pa, pb = set_plays(na, nb)
                    note = (f'  (plays differ: {na} vs {nb}; the set uses plays '
                            f'{", ".join(str(i + 1) for i in pa)} of {ta.title} and '
                            f'{", ".join(str(i + 1) for i in pb)} of {tb.title})')
                print(f'  {ta.title} + {tb.title}{note}')
        if lib.waiting:
            print('sets: waiting for a recording (the name must match exactly; case and spaces don\'t matter):')
            for a, b in lib.waiting:
                missing = [t for t in (a, b) if tune_key(t) not in lib.by_key]
                print(f'  {a} + {b}  (no recording: {", ".join(missing)})')


def main(argv=None):
    ap = argparse.ArgumentParser(prog='sync-tunes', description=__doc__.split('\n\n')[0])
    ap.add_argument('--no-flash', action='store_true', help='do everything except writing to the board')
    ap.add_argument('--built-in', action='store_true',
                    help=f'write the built-in flash `tunes` partition ({FLASH_BITRATE_KBPS} kbps, '
                         f'{FLASH_SAMPLE_RATE / 1000:g} kHz) instead of the SD card ({SD_BITRATE_KBPS} kbps, '
                         f'{SD_SAMPLE_RATE / 1000:g} kHz)')
    ap.add_argument('--library', metavar='NAME', action='append',
                    help='sync recordings/NAME/ (markers in markers/NAME/) instead of your own tunes: for another '
                         'board. markers/NAME/library.txt can make each recording into slow + full speed and name '
                         'the library. Give it more than once for several libraries on one board ("own" = your '
                         'own tunes); the board then asks which library first')
    ap.add_argument('--new-library', metavar='NAME',
                    help='make the folders for a new library (recordings/NAME/, markers/NAME/library.txt) and stop')
    ap.add_argument('--preview-images', action='store_true',
                    help='write a page (build-tunes/.../preview/index.html) showing each tune\'s picture on a mock '
                         f'of the board\'s screen at {", ".join(map(str, IMAGE_SIZES))} px, and stop (board not touched)')
    ap.add_argument('--wipe-card', action='store_true',
                    help='allow erasing an SD card that does not hold tunes yet (a new card)')
    ap.add_argument('--write-test-fixture', metavar='PATH', help=argparse.SUPPRESS)
    args = ap.parse_args(argv)

    if args.write_test_fixture:   # index_v2.bin or index_v3.bin
        version = int(re.search(r'v(\d+)', Path(args.write_test_fixture).name).group(1))
        Path(args.write_test_fixture).write_bytes(write_index(fixture_tunes(version), version,
                                                             fixture_libraries(version)))
        return 0

    if args.new_library:
        return new_library(args.new_library)
    names = args.library or [OWN_LIBRARY]
    if len({n.lower() for n in names}) != len(names):
        raise SyncError('a library is named twice')
    for n in names:
        library_dirs(n)   # check every name before the slow part
    to_card = not args.built_in
    kbps = SD_BITRATE_KBPS if to_card else FLASH_BITRATE_KBPS
    rate = SD_SAMPLE_RATE if to_card else FLASH_SAMPLE_RATE
    build = BUILD if names == [OWN_LIBRARY] else BUILD / '+'.join(names)
    icons = load_icons()
    libs = [load_library(n, kbps, rate, icons) for n in names]
    if len({lib.title.lower() for lib in libs}) != len(libs):
        raise SyncError('two libraries have the same name: set "name:" in one\'s library.txt')
    tunes = [t for lib in libs for t in lib.tunes]
    if args.preview_images:
        page = write_preview(libs, build / 'preview')
        print(f'sync-tunes: preview written: {page.relative_to(ROOT)} (open it in a browser). Board not touched.')
        return 0

    # 3. index + size check
    files = [(f'T{i:02d}.MP3', t) for i, t in enumerate(tunes, 1)]
    pictures = {}   # tune (id()) -> (8.3 name, LVGL image bytes): SD card only (the built-in partition has no room)
    if to_card:
        for i, t in enumerate(tunes, 1):
            if t.image_src:
                pictures[id(t)] = (f'I{i:02d}.IMG', make_image(t.image_src)[0])
    index_libs, at = [], 0
    for lib in libs:
        index_libs.append(IndexLibrary(lib.title, at, len(lib.tunes)))
        at += len(lib.tunes)
    index = write_index([IndexTune(t.tune_id, t.title, name, rate, CHANNELS, t.stream.total_samples,
                                   len(t.stream.audio), t.stream.delay, MP3_SAMPLES_PER_FRAME, t.markers_ms,
                                   seconds_table(t.stream), icons[t.icon],
                                   t.colour if t.colour is not None else default_colour(t.title), t.partner_id,
                                   t.artist, pictures.get(id(t), ('', b''))[0])
                         for name, t in files], libraries=index_libs)
    root_files = len(files) + len(pictures) + 1
    if root_files > (SD_ROOT_ENTRIES if to_card else ROOT_ENTRIES):
        raise SyncError(f'{root_files} files are more than the card\'s root directory holds; sync fewer tunes')
    read_index(index)  # self-check
    total_min = sum(t.stream.total_samples for t in tunes) / rate / 60
    if to_card:
        clusters, spc = sd_layout([len(t.stream.audio) for _, t in files] + [len(index)]
                                  + [len(img) for _, img in pictures.values()])
        where = 'the SD card'
    else:
        part = partition_size(PARTITIONS_CSV, PARTITION_NAME)
        where = f'the built-in "{PARTITION_NAME}" partition'
        capacity = fat_data_bytes(part)
        used = sum(on_disk(len(t.stream.audio)) for _, t in files) + on_disk(len(index))
        if used > capacity:
            print(f'sync-tunes: REFUSED, nothing written. {len(tunes)} tunes ({total_min:.1f} min) need {mb(used)}; '
                  f'the {PARTITION_NAME} partition holds {mb(capacity)}.')
            print(f'  Over by {mb(used - capacity)} (~{minutes_at_bitrate(used - capacity, kbps):.1f} min at {kbps} '
                  'kbps). Move recordings out of recordings/ until it fits, or use the SD card. Sizes:')
            for _, t in sorted(files, key=lambda f: -len(f[1].stream.audio)):
                print(f'    {mb(on_disk(len(t.stream.audio)))}  {t.title}')
            return 2

    # 4. image
    stage = build / 'image'
    if stage.exists():
        shutil.rmtree(stage)
    stage.mkdir(parents=True)
    for name, t in files:
        (stage / name).write_bytes(t.stream.audio)
    for name, img in pictures.values():
        (stage / name).write_bytes(img)
    (stage / 'INDEX.BIN').write_bytes(index)
    if to_card:
        image = build / 'card.img'
        image.write_bytes(fat16_image([(name, t.stream.audio) for name, t in files] + list(pictures.values())
                                      + [('INDEX.BIN', index)],
                                      clusters, spc, volume_id=zlib.crc32(index), root_entries=SD_ROOT_ENTRIES))
        part = image.stat().st_size
    else:
        image = build / 'tunes.img'
        run([sys.executable, str(Path(os.environ['IDF_PATH']) / 'components' / 'fatfs' / 'fatfsgen.py'), str(stage),
             '--output_file', str(image), '--partition_size', str(part), '--sector_size', str(SECTOR)])
        if image.stat().st_size != part:
            raise SyncError(f'image is {image.stat().st_size} bytes, partition is {part}')

    # 5. write
    if args.no_flash:
        print(f'sync-tunes: --no-flash: image at {image.relative_to(ROOT)}, board not touched')
        card = None
    elif to_card:
        card = write_card(image.read_bytes(), len(tunes), args.wipe_card)
    else:
        port = run([sys.executable, str(ROOT / 'tools' / 'monitor.py'), '--print-port']).strip()
        print(f'sync-tunes: writing {image.relative_to(ROOT)} to the "{PARTITION_NAME}" partition of the ESP32-S3 '
              f'at {port} (erase + write, ~2-3 min)')
        # --ignore-readonly: `readonly` marks the partition read-only for the firmware; this is the one tool that writes
        # it. parttool reads the partition table from the board itself, so the offset always matches the device.
        r = subprocess.run([sys.executable,
                            str(Path(os.environ['IDF_PATH']) / 'components' / 'partition_table' / 'parttool.py'),
                            '--port', port, 'write_partition', '--partition-name', PARTITION_NAME,
                            '--input', str(image), '--ignore-readonly'])  # output shown: progress + hash check
        if r.returncode != 0:
            raise SyncError(f'parttool failed ({r.returncode}); the {PARTITION_NAME} partition may be incomplete, '
                            'run ./sync-tunes --built-in again')

    # 6. tidy the cache: files nothing uses any more (the recordings themselves are never touched)
    try:
        pruned, freed = prune_cache(BUILD / 'cache')
    except SyncError as e:          # the sync itself worked: say why nothing was tidied, don't fail
        print(f'cache: not tidied ({e})')
        pruned, freed = 0, 0

    # 7. report
    shown = ', '.join(f'"{lib.title}"' for lib in libs)
    print(f'\nsync-tunes: {len(tunes)} tunes in {len(libs)} librar{"ies" if len(libs) > 1 else "y"} ({shown}) for {where} '
          f'({total_min:.1f} min, MP3 {kbps} kbps mono {rate / 1000:g} kHz)')
    names_of = {id(t): name for name, t in files}
    for lib in libs:
        if len(libs) > 1:
            print(f'  {lib.title}:')
        for t in lib.tunes:
            marks = ', '.join(format_time_ms(m) for m in t.markers_ms) or '-'
            colour = t.colour if t.colour is not None else default_colour(t.title)
            pic = 'picture' if id(t) in pictures else t.icon
            print(f'  {names_of[id(t)]}  {t.tune_id:08x}  {format_time_ms(t.stream.total_samples * 1000 // rate):>7}  '
                  f'starts: {marks:<22} {pic:<9} #{colour:06X}  {t.title}' + (f'  ({t.artist})' if t.artist else ''))
    if to_card:
        if card:
            usable = min(card, FAT16_MAX_CLUSTERS * 64 * SD_SECTOR)
            print(f'space: {mb(part)} used of the {mb(card)} card ({-(-100 * part // usable)} % of {mb(usable)} '
                  f'usable), {mb(usable - part)} left (~{minutes_at_bitrate(usable - part, kbps) / 60:.1f} hours at '
                  f'{kbps} kbps)')
        else:
            print(f'space: {mb(part)} needed on the SD card')
    else:
        print(f'space: {mb(used)} used of {mb(capacity)}, {mb(capacity - used)} left '
              f'(~{minutes_at_bitrate(capacity - used, kbps):.0f} min at {kbps} kbps)')
    if pruned:
        print(f'cache: removed {pruned} old files from {(BUILD / "cache").relative_to(ROOT)} ({mb(freed)} freed)')
    for lib in libs:
        report_library(lib)
    return 0


if __name__ == '__main__':
    try:
        sys.exit(main())
    except SyncError as e:
        print(f'sync-tunes: error: {e}', file=sys.stderr)
        sys.exit(1)
