"""Host tests for tools/sync_tunes.py (stdlib only; run by ./test). No ffmpeg, IDF or board needed."""
import os
import shutil
import re
import struct
import subprocess
import sys
import tempfile
import unittest
import unicodedata
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent.parent / 'tools'))
import sync_tunes as st  # noqa: E402
import board_link as bl  # noqa: E402
import mark  # noqa: E402

FIXTURE = HERE / 'fixtures' / 'index_v2.bin'
FIXTURE_V3 = HERE / 'fixtures' / 'index_v3.bin'
FIXTURE_V4 = HERE / 'fixtures' / 'index_v4.bin'
FIXTURE_V5 = HERE / 'fixtures' / 'index_v5.bin'


class Titles(unittest.TestCase):
    def test_nfd_and_trailing_space_give_the_same_title_and_id(self):
        nfd = unicodedata.normalize('NFD', 'Nóra Chríonna')
        self.assertNotEqual(nfd, 'Nóra Chríonna')
        self.assertEqual(st.tune_title(nfd + ' '), 'Nóra Chríonna')
        self.assertEqual(st.tune_id(nfd), st.tune_id('Nóra Chríonna'))
        self.assertEqual(st.tune_title('The Wise Maid  '), 'The Wise Maid')

    def test_key_ignores_case_and_whitespace_runs(self):
        self.assertEqual(st.tune_key('  Ratlan  BOG '), 'ratlan bog')
        self.assertEqual(st.tune_id('Clare Jig'), st.tune_id('clare   jig'))
        self.assertNotEqual(st.tune_id('Clare Jig'), st.tune_id('Clare Reel'))

    def test_fnv1a_reference_vectors(self):
        self.assertEqual(st.fnv1a32(b''), 0x811C9DC5)
        self.assertEqual(st.fnv1a32(b'a'), 0xE40C292C)
        self.assertEqual(st.fnv1a32(b'foobar'), 0xBF9CF968)

    def test_id_is_pinned(self):
        # Play history will be keyed by this value: it must never change for a given title.
        self.assertEqual(st.tune_id('Clare Jig'), st.fnv1a32(b'clare jig'))

    def test_scan_refuses_two_recordings_with_the_same_id(self):
        with tempfile.TemporaryDirectory() as d:
            (Path(d) / 'Clare Jig.m4a').write_bytes(b'')
            (Path(d) / 'clare  jig .m4a').write_bytes(b'')
            with self.assertRaises(st.SyncError):
                st.scan(Path(d))

    def test_scan_orders_by_title_and_ignores_other_files(self):
        with tempfile.TemporaryDirectory() as d:
            for n in ('b tune.m4a', 'A tune.m4a', 'notes.txt', '.DS_Store'):
                (Path(d) / n).write_bytes(b'')
            (Path(d) / 'not-synced').mkdir()
            (Path(d) / 'not-synced' / 'C tune.m4a').write_bytes(b'')
            tunes, ignored = st.scan(Path(d))
            self.assertEqual([t.title for t in tunes], ['A tune', 'b tune'])
            self.assertEqual(ignored, ['notes.txt'])

    def test_scan_takes_mp3_too(self):
        with tempfile.TemporaryDirectory() as d:
            for n in ('The Hut Set.mp3', 'Clare Jig.m4a'):
                (Path(d) / n).write_bytes(b'')
            self.assertEqual([t.title for t in st.scan(Path(d))[0]], ['Clare Jig', 'The Hut Set'])


class Markers(unittest.TestCase):
    def test_times(self):
        self.assertEqual(st.parse_time_ms('1:25.4'), 85400)
        self.assertEqual(st.parse_time_ms('85.4'), 85400)
        self.assertEqual(st.parse_time_ms('0:07'), 7000)
        for bad in ('1:75', 'abc', '1:2:3', '-1', ''):
            with self.assertRaises(ValueError):
                st.parse_time_ms(bad)
        self.assertEqual(st.format_time_ms(85400), '1:25.4')
        self.assertEqual(st.format_time_ms(6800), '0:06.8')

    def test_parse_file_with_comments(self):
        text = '# header\n0:06.8  # play 1\n\n1:25.0\n2:22.3\n'
        self.assertEqual(st.parse_markers(text, 200000, 'f'), [6800, 85000, 142300])

    def test_parse_errors_name_the_line(self):
        cases = {'0:10\n0:05\n': 'f:2', '0:10\nhello\n': 'f:2', '5:00\n': 'f:1'}
        for text, where in cases.items():
            with self.assertRaises(st.SyncError) as cm:
                st.parse_markers(text, 200000, 'f')
            self.assertIn(where, str(cm.exception))
        with self.assertRaises(st.SyncError):
            st.parse_markers(''.join(f'{i}\n' for i in range(1, 10)), 200000, 'f')

    def test_proposal_file_round_trips(self):
        text = st.marker_file_text('Clare Jig', [6800, 101000, 157800], '2026-11-15')
        self.assertEqual(st.parse_markers(text, 200000, 'f'), [6800, 101000, 157800])
        self.assertIn('./mark "Clare Jig"', text)

    def test_mark_keeps_icon_and_colour(self):
        text = st.marker_file_text('Clare Jig', [6800, 99000], '2026-11-26', how='set with ./mark', icon='leaf',
                                   colour=0x2EC4B6)
        tf = st.parse_tune_file(text, 200000, 'f', st.load_icons())
        self.assertEqual((tf.starts, tf.icon, tf.colour), ([6800, 99000], 'leaf', 0x2EC4B6))
        self.assertIn('Set with ./mark on 2026-11-26', text)

    def test_never_overwrites(self):
        with tempfile.TemporaryDirectory() as d:
            p = Path(d) / 'markers' / 'Clare Jig.txt'
            st.write_new_file(p, 'mine\n')
            with self.assertRaises(FileExistsError):
                st.write_new_file(p, 'proposal\n')
            self.assertEqual(p.read_text(), 'mine\n')

    def test_find_marker_files_matches_by_key_and_refuses_duplicates(self):
        with tempfile.TemporaryDirectory() as d:
            nfd = unicodedata.normalize('NFD', 'Nóra Chríonna')
            (Path(d) / f'{nfd}.txt').write_text('')
            found = st.find_marker_files(Path(d))
            self.assertIn(st.tune_key('Nóra Chríonna'), found)
            (Path(d) / 'nóra chríonna.txt').write_text('')
            if len(list(Path(d).glob('*.txt'))) == 2:  # case-insensitive filesystems merge the two names
                with self.assertRaises(st.SyncError):
                    st.find_marker_files(Path(d))


class Theme(unittest.TestCase):
    ICONS = {'leaf': 0xF06C, 'music': 0xF001}

    def test_icon_and_colour_lines(self):
        text = '# Clare Jig\n0:06.8\nicon: Leaf   # a comment\ncolour: #2ec4b6\n1:41.0\n'
        tf = st.parse_tune_file(text, 200000, 'f', self.ICONS)
        self.assertEqual((tf.starts, tf.icon, tf.colour), ([6800, 101000], 'leaf', 0x2EC4B6))
        self.assertEqual(st.parse_tune_file('color: 102030\n', 200000, 'f').colour, 0x102030)

    def test_artist_line(self):
        tf = st.parse_tune_file('artist:  Phil Cunningham / Aly Bain  # tag had slashes\n', 200000, 'f')
        self.assertEqual(tf.artist, 'Phil Cunningham, Aly Bain')
        self.assertEqual(st.parse_tune_file('artist:\n', 200000, 'f').artist, '')   # hides the tag's artist
        self.assertIsNone(st.parse_tune_file('0:01\n', 200000, 'f').artist)       # use the tag's artist

    def test_clean_artist(self):
        self.assertEqual(st.clean_artist('Phil Cunningham / Aly Bain / Jerry Douglas'),
                         'Phil Cunningham, Aly Bain, Jerry Douglas')
        self.assertEqual(st.clean_artist(unicodedata.normalize('NFD', ' Máirtín  O\'Connor ')), 'Máirtín O\'Connor')
        self.assertEqual(st.clean_artist(''), '')
        self.assertEqual(st.fit_bytes('aá', 2), 'a')   # never cuts a character in half

    def test_bad_theme_lines_name_the_line(self):
        bad = {'icon: spaceship\n': 'f:1', '0:01\nicon: leaf\nicon: music\n': 'f:3', 'colour: red\n': 'f:1',
               'colour: #123\n': 'f:1', 'tempo: 120\n': 'f:1', 'artist: a\nartist: b\n': 'f:2',
               f'artist: {"x" * 65}\n': 'f:1'}
        for text, where in bad.items():
            with self.assertRaises(st.SyncError) as cm:
                st.parse_tune_file(text, 200000, 'f', self.ICONS)
            self.assertIn(where, str(cm.exception))

    def test_icon_list_matches_the_font(self):
        icons = st.load_icons()
        self.assertEqual(icons['music'], 0xF001)
        self.assertIn(st.DEFAULT_ICON, icons)
        self.assertTrue(all(0xE000 <= cp <= 0xF8FF for cp in icons.values()))
        self.assertEqual(len(set(icons.values())), len(icons))

    def test_default_colour_comes_from_the_list_by_name(self):
        self.assertEqual(st.djb2(b''), 5381)
        self.assertEqual(st.djb2(b'a'), 177670)                     # 5381 * 33 + 97
        c = st.default_colour('Clare Jig')
        self.assertEqual(c, st.default_colour('clare  jig '))       # same tune, same colour
        self.assertEqual(c, st.AUTO_COLOURS[st.djb2(b'clare jig') % 8])
        titles = [f'Tune {i}' for i in range(40)]
        self.assertTrue(all(st.default_colour(t) in st.AUTO_COLOURS for t in titles))
        self.assertGreater(len({st.default_colour(t) for t in titles}), 4)   # spread over the list


class Play1Proposal(unittest.TestCase):
    STEP = st.ENV_STEP_S

    def env(self, seconds, level):
        return [level] * int(round(seconds / self.STEP))

    def test_skips_lead_in_and_count_in_clicks(self):
        env = self.env(2.0, -75)
        for _ in range(4):                       # clicks: 0.15 s loud every 1.2 s
            env += self.env(0.15, -20) + self.env(1.05, -72)
        env += self.env(60.0, -19)               # music starts at 2.0 + 4 * 1.2 = 6.8 s
        self.assertEqual(st.propose_play1_start(env), 6700)

    def test_short_dips_inside_music_do_not_matter(self):
        env = self.env(3.0, -70)
        for _ in range(30):
            env += self.env(1.9, -18) + self.env(0.1, -45)
        self.assertEqual(st.propose_play1_start(env), 2900)

    def test_silence_gives_no_proposal(self):
        self.assertIsNone(st.propose_play1_start(self.env(30, -90)))


def mp3_frame(main_data_begin, bitrate_index=1, pad=b''):
    """MPEG-1 Layer III, 32 kHz, mono, no CRC; 32 kbps -> 144 bytes."""
    hdr = bytes([0xFF, 0xFB, (bitrate_index << 4) | (2 << 2), 0xC0])
    side = bytes([main_data_begin >> 1, (main_data_begin & 1) << 7]) + bytes(15)
    length = 144000 * st._BITRATES_V1_L3[bitrate_index] // 32000
    body = (hdr + side + pad)[:length]
    return body + bytes(length - len(body))


def info_frame(delay, padding):
    tag = b'Info' + struct.pack('>I', 0)       # no optional fields
    lame = b'Lavc62.28' + bytes(12) + bytes([delay >> 4, ((delay & 15) << 4) | (padding >> 8), padding & 255])
    return mp3_frame(0, bitrate_index=2, pad=tag + lame)  # 40 kbps Info frame, as ffmpeg writes


class Mp3(unittest.TestCase):
    def stream(self, mdbs, delay=576, padding=1472):
        return info_frame(delay, padding) + b''.join(mp3_frame(m) for m in mdbs)

    def test_header(self):
        h = st.parse_mp3_header(mp3_frame(0))
        self.assertEqual((h.length, h.sample_rate, h.channels, h.bitrate_kbps, h.side_info), (144, 32000, 1, 32, 17))
        self.assertIsNone(st.parse_mp3_header(b'\xff\xf3\x18\xc0'))   # MPEG-2: not supported
        self.assertIsNone(st.parse_mp3_header(b'ID3\x04'))

    def test_info_frame_is_dropped_and_timeline_matches_lame(self):
        s = st.parse_mp3(self.stream([0] * 100))
        self.assertEqual(len(s.offsets), 100)
        self.assertEqual(s.offsets[:2], [0, 144])
        self.assertEqual(len(s.audio), 100 * 144)
        self.assertEqual(s.delay, 576 + 529)
        self.assertEqual(s.total_samples, 100 * 1152 - 1105 - (1472 - 529))

    def test_id3v2_prefix_is_skipped(self):
        id3 = b'ID3\x04\x00\x00' + bytes([0, 0, 0, 10]) + bytes(10)
        self.assertEqual(len(st.parse_mp3(id3 + self.stream([0] * 10)).offsets), 10)

    def test_missing_info_frame_is_refused(self):
        with self.assertRaises(st.SyncError):
            st.parse_mp3(b''.join(mp3_frame(0) for _ in range(5)))

    def test_reservoir_pre_roll(self):
        # main data per frame = 144 - 4 - 17 = 123 bytes
        s = st.parse_mp3(self.stream([0] * 10 + [124, 0, 123, 369]))
        self.assertEqual(st.decode_start_frame(s, 0), 0)
        self.assertEqual(st.decode_start_frame(s, 5), 4)       # no reservoir: only the overlap frame before it
        self.assertEqual(st.decode_start_frame(s, 10), 7)      # 124 bytes reach into frames 9 and 8, overlap 7
        self.assertEqual(st.decode_start_frame(s, 11), 10)
        self.assertEqual(st.decode_start_frame(s, 12), 10)     # exactly one frame's 123 bytes: frame 11, overlap 10
        self.assertEqual(st.decode_start_frame(s, 13), 9)      # 369 bytes = frames 12, 11, 10; overlap 9
        with self.assertRaises(st.SyncError):
            st.decode_start_frame(st.parse_mp3(self.stream([0, 200])), 1)

    def test_seconds_table_covers_every_frame_of_each_second(self):
        s = st.parse_mp3(self.stream([0] * 200))
        table = st.seconds_table(s)
        self.assertEqual(len(table), -(-s.total_samples // 32000))
        for sec, (off, f) in enumerate(table):
            self.assertEqual(off, f * 144)
            first = (sec * 32000 + s.delay) // 1152
            self.assertEqual(f, max(0, first - 1))


def mp3_frame_44k(main_data_begin, padded, bitrate_index=7, pad=b''):
    """MPEG-1 Layer III, 44.1 kHz, mono, no CRC; 96 kbps -> 313 bytes, 314 with the padding bit (as LAME alternates)."""
    hdr = bytes([0xFF, 0xFB, (bitrate_index << 4) | (0 << 2) | (int(padded) << 1), 0xC0])
    side = bytes([main_data_begin >> 1, (main_data_begin & 1) << 7]) + bytes(15)
    length = 144000 * st._BITRATES_V1_L3[bitrate_index] // 44100 + int(padded)
    body = (hdr + side + pad)[:length]
    return body + bytes(length - len(body))


class Mp3At44k(unittest.TestCase):
    """SD card format since 2026-11-26: frame lengths vary by the padding byte, so offsets must follow each header."""

    def stream(self, n, delay=576, padding=1472):
        tag = b'Info' + struct.pack('>I', 0)
        lame = b'Lavc62.28' + bytes(12) + bytes([delay >> 4, ((delay & 15) << 4) | (padding >> 8), padding & 255])
        frames = [mp3_frame_44k(0, i % 3 != 0) for i in range(n)]   # roughly LAME's 313/314 pattern
        return mp3_frame_44k(0, False, pad=tag + lame) + b''.join(frames), frames

    def test_offsets_follow_padding(self):
        data, frames = self.stream(120)
        s = st.parse_mp3(data)
        self.assertEqual((s.sample_rate, s.channels, s.bitrate_kbps), (44100, 1, 96))
        self.assertEqual(len(s.offsets), 120)
        self.assertEqual(s.offsets[:4], [0, 313, 627, 941])
        self.assertEqual(s.offsets[-1] + len(frames[-1]), len(s.audio))
        self.assertEqual(s.total_samples, 120 * 1152 - 1105 - (1472 - 529))

    def test_seconds_table_at_44k(self):
        s = st.parse_mp3(self.stream(200)[0])
        table = st.seconds_table(s)
        self.assertEqual(len(table), -(-s.total_samples // 44100))
        for sec, (off, f) in enumerate(table):
            self.assertEqual(off, s.offsets[f])
            self.assertEqual(f, max(0, (sec * 44100 + s.delay) // 1152 - 1))

    def test_card_and_flash_rates(self):
        # Card: the A2DP sender's fixed input rate (no resampling on the board). Flash: unchanged. Both DAC-verified.
        self.assertEqual(st.SD_SAMPLE_RATE, 44100)
        self.assertEqual(st.FLASH_SAMPLE_RATE, 32000)


class Index(unittest.TestCase):
    def test_round_trip(self):
        for version in (2, 3, 4, 5):
            tunes, libs = st.fixture_tunes(version), st.fixture_libraries(version)
            data = st.write_index(tunes, version, libs)
            self.assertEqual(st.read_index(data), tunes)
            if libs:
                self.assertEqual(st.read_index_full(data)[0], libs)

    def test_golden_fixtures_are_unchanged(self):
        # If the format changes on purpose, regenerate both and update the C tests too:
        #   python3 tools/sync_tunes.py --write-test-fixture tests/host/fixtures/index_v2.bin
        #   python3 tools/sync_tunes.py --write-test-fixture tests/host/fixtures/index_v3.bin
        #   python3 tools/sync_tunes.py --write-test-fixture tests/host/fixtures/index_v4.bin
        #   python3 tools/sync_tunes.py --write-test-fixture tests/host/fixtures/index_v5.bin
        self.assertEqual(st.write_index(st.fixture_tunes(2), 2), FIXTURE.read_bytes())
        self.assertEqual(st.write_index(st.fixture_tunes(3), 3), FIXTURE_V3.read_bytes())
        self.assertEqual(st.write_index(st.fixture_tunes(4), 4), FIXTURE_V4.read_bytes())
        self.assertEqual(st.write_index(st.fixture_tunes(), libraries=st.fixture_libraries()),
                         FIXTURE_V5.read_bytes())

    def test_v5_libraries_and_images(self):
        libs, tunes = st.read_index_full(FIXTURE_V5.read_bytes())
        self.assertEqual([(l.name, l.first, l.count) for l in libs], [('My tunes', 0, 2), ("Dad's tunes", 2, 1)])
        self.assertEqual([t.image for t in tunes], ['', 'I02.IMG', 'I03.IMG'])
        self.assertEqual(tunes[0].tune_id, tunes[2].tune_id)      # same title, two libraries
        self.assertEqual(st.read_index_full(FIXTURE_V4.read_bytes())[0], [st.IndexLibrary('', 0, 2)])
        bad = [[st.IndexLibrary('A', 0, 1), st.IndexLibrary('B', 2, 2)],     # a gap
               [st.IndexLibrary('A', 0, 4)],                               # more tunes than there are
               [st.IndexLibrary('A', 0, 2), st.IndexLibrary('a', 2, 1)],   # same name (ID)
               [st.IndexLibrary('', 0, 3)]]                                # no name
        for libraries in bad:
            with self.assertRaises(st.SyncError, msg=libraries):
                st.write_index(st.fixture_tunes(), libraries=libraries)
        with self.assertRaises(st.SyncError):
            st.write_index(st.fixture_tunes(5), 4)        # v4 has nowhere to put an image

    def test_v4_carries_the_artist(self):
        clare, nora = st.read_index(FIXTURE_V4.read_bytes())
        self.assertEqual((clare.artist, nora.artist), ('Máirtín O\'Connor', ''))
        self.assertEqual(clare.partner_id, nora.tune_id)   # the fields before it still line up
        self.assertEqual(clare.markers_ms, [500, 2000])    # and the ones after it
        with self.assertRaises(st.SyncError):
            st.write_index(st.fixture_tunes(4), 3)         # v3 has nowhere to put an artist

    def test_v3_carries_the_partner(self):
        clare, nora = st.read_index(FIXTURE_V3.read_bytes())
        self.assertEqual(clare.partner_id, nora.tune_id)
        self.assertEqual(nora.partner_id, clare.tune_id)
        self.assertTrue(all(t.partner_id == 0 for t in st.read_index(FIXTURE.read_bytes())))

    def test_corruption_is_detected(self):
        data = bytearray(st.write_index(st.fixture_tunes()))
        data[20] ^= 1
        with self.assertRaises(st.SyncError):
            st.read_index(bytes(data))
        with self.assertRaises(st.SyncError):
            st.read_index(bytes(data[:10]))


class Sets(unittest.TestCase):
    def test_parse(self):
        text = '# sets\nClare Jig + Nóra Chríonna\n\n  Donald Blue  +  The Blacksmith  # reels\n'
        self.assertEqual(st.parse_sets(text, 'sets.txt'),
                         [(2, 'Clare Jig', 'Nóra Chríonna'), (4, 'Donald Blue', 'The Blacksmith')])

    def test_errors_name_the_line(self):
        for text, line in (('Clare Jig\n', 1), ('A + \n', 1), ('A + B + C\n', 1), ('\nA + a\n', 2),
                           ('A + B\nC + b\n', 2)):
            with self.assertRaisesRegex(st.SyncError, f'sets.txt:{line}:'):
                st.parse_sets(text, 'sets.txt')

    def test_resolve_pairs_both_ways_and_lists_waiting(self):
        pairs = st.parse_sets('clare jig + Nóra Chríonna\nThe Rolling Wave + The Kesh Jig\n', 'sets.txt')
        partner, waiting = st.resolve_sets(pairs, ['Clare Jig', 'Nóra Chríonna', 'The Rolling Wave'])
        self.assertEqual(partner, {st.tune_key('Clare Jig'): st.tune_key('Nóra Chríonna'),
                                   st.tune_key('Nóra Chríonna'): st.tune_key('Clare Jig')})
        self.assertEqual(waiting, [('The Rolling Wave', 'The Kesh Jig')])

    def test_plays_first_with_first_last_with_last(self):
        self.assertEqual(st.set_plays(3, 3), ([0, 1, 2], [0, 1, 2]))
        self.assertEqual(st.set_plays(3, 2), ([0, 2], [0, 1]))
        self.assertEqual(st.set_plays(2, 3), ([0, 1], [0, 2]))
        self.assertEqual(st.set_plays(4, 3), ([0, 1, 3], [0, 1, 2]))
        self.assertEqual(st.set_plays(1, 3), ([0], [0]))

    def test_sets_file_is_not_a_marker_file(self):
        with tempfile.TemporaryDirectory() as d:
            (Path(d) / 'sets.txt').write_text('A + B\n')
            (Path(d) / 'Clare Jig.txt').write_text('')
            self.assertEqual(list(st.find_marker_files(Path(d))), [st.tune_key('Clare Jig')])

    def test_repo_sets_file_parses(self):
        path = HERE.parent.parent / 'markers' / 'sets.txt'
        self.assertGreaterEqual(len(st.parse_sets(path.read_text(encoding='utf-8'), 'markers/sets.txt')), 8)


class Pictures(unittest.TestCase):
    def test_lvgl_image_header_and_pixels(self):
        size = 8
        img, shown = st.lvgl_image(bytes((255, 0, 0)) * size * size, size)
        (hdr,) = struct.unpack_from('<I', img)
        self.assertEqual((hdr & 0x1F, hdr >> 10 & 0x7FF, hdr >> 21), (st.LV_IMG_CF_TRUE_COLOR, size, size))
        self.assertEqual(len(img), 4 + size * size * 2)
        px = lambda x, y: img[4 + 2 * (y * size + x):6 + 2 * (y * size + x)]
        self.assertEqual(px(4, 4), b'\xf8\x00')   # pure red, RGB565 high byte first (LV_COLOR_16_SWAP)
        self.assertEqual(px(0, 0), b'\x00\x00')   # corner: outside the circle, black
        self.assertEqual(shown[3 * (4 * size + 4):3 * (4 * size + 4) + 3], bytes((255, 0, 0)))
        with self.assertRaises(st.SyncError):
            st.lvgl_image(b'\0' * 10, size)

    def test_circle_edge_is_smooth(self):
        cov = st.circle_coverage(20)
        self.assertEqual(cov[10 * 20 + 10], 1.0)
        self.assertEqual(cov[0], 0.0)
        self.assertTrue(any(0 < c < 1 for c in cov))                       # partly covered edge pixels
        self.assertAlmostEqual(sum(cov), 3.14159 * 100, delta=4)          # area of the circle
        self.assertEqual(cov, [cov[y * 20 + 19 - x] for y in range(20) for x in range(20)])   # symmetric

    def test_png(self):
        data = st.png_bytes(bytes(range(12)) * 2, 2, 4)
        self.assertEqual(data[:8], b'\x89PNG\r\n\x1a\n')
        self.assertEqual(struct.unpack('>II', data[16:24]), (2, 4))

    def test_placement_matches_the_firmware(self):
        ui = (HERE.parent.parent / 'firmware' / 's3' / 'main' / 'ui.c').read_text(encoding='utf-8')
        self.assertEqual(st.PIC_Y, int(re.search(r'#define PIC_Y\s+(-?\d+)', ui).group(1)))
        for name in ('TITLE_TOP', 'GAP_ARTIST', 'GAP_TIME', 'GAP_SUB', 'STACK_BOTTOM'):
            self.assertEqual(getattr(st, name), int(re.search(rf'#define {name}\s+(-?\d+)', ui).group(1)), name)
        self.assertEqual(st.image_centre_y(96), st.PIC_Y)
        self.assertEqual(st.layout_stack(1, True), (4, 28, 65, 95))     # a typical tune of Dad's

    def test_image_source(self):
        with tempfile.TemporaryDirectory() as d:
            rec, mk = Path(d) / 'rec', Path(d) / 'mk'
            rec.mkdir()
            mk.mkdir()
            song = rec / 'Clare Jig.m4a'
            song.write_bytes(b'not audio')
            self.assertIsNone(st.image_source('Clare Jig', song, mk))      # no picture, unreadable file: none
            (rec / 'clare  jig.JPG').write_bytes(b'x')
            self.assertEqual(st.image_source('Clare Jig', song, mk), rec / 'clare  jig.JPG')
            (mk / 'Clare Jig.png').write_bytes(b'x')
            self.assertEqual(st.image_source('Clare Jig', song, mk), mk / 'Clare Jig.png')   # markers/ first


class Libraries(unittest.TestCase):
    def test_parse(self):
        lib = st.parse_library('# dad\nspeeds: 75 100   # slow, full\nstretch: atempo\n', 'l')
        self.assertEqual((lib.speeds, lib.stretch), ([75, 100], 'atempo'))
        self.assertEqual(st.parse_library('speeds: 60%, 80%, 100%\n', 'l'), st.Library([60, 80, 100], 'rubberband'))
        self.assertEqual(st.parse_library("name: Dad's tunes\n", 'l'), st.Library([], 'rubberband', "Dad's tunes"))
        self.assertEqual(st.parse_library('speeds: 75 100\nname: Reels\n', 'l').name, 'Reels')

    def test_titles(self):
        self.assertEqual(st.library_title('own'), 'My tunes')
        self.assertEqual(st.library_title(None), 'My tunes')
        self.assertEqual(st.library_title('scottish_tunes'), 'Scottish tunes')
        self.assertEqual(st.library_title('teacher-2026'), 'Teacher 2026')
        self.assertEqual(st.library_id('My tunes'), st.library_id('my  TUNES'))   # normalised like a title

    def test_errors_name_the_line(self):
        bad = {'speeds: 100 75\n': 'l:1', 'speeds: 75\n': 'l:1', 'speeds: 20 100\n': 'l:1', 'speeds: 75 101\n': 'l:1',
               'speeds: slow fast\n': 'l:1', 'speeds: 75 100\nstretch: magic\n': 'l:2', 'tempo: 90\n': 'l:1',
               'speeds: 75 100\nspeeds: 50 100\n': 'l:2', 'just words\n': 'l:1', '# nothing\n': 'speeds',
               'name: a\nname: b\n': 'l:2', 'name: ' + 'x' * 41 + '\n': 'l:1', 'name: a\nstretch: atempo\n': 'stretch'}
        for text, where in bad.items():
            with self.assertRaises(st.SyncError, msg=text) as cm:
                st.parse_library(text, 'l')
            self.assertIn(where, str(cm.exception))

    def test_starts_follow_each_speed_and_the_gap(self):
        # 3 s at 50 % = 6 s, then 2 s of silence, then the 3 s original
        self.assertEqual(st.speed_starts([6 * 44100, 3 * 44100], 44100), ([0, 8000], 11 * 44100))
        # a start never falls in the gap before it (rounded up to the next whole ms)
        starts, _ = st.speed_starts([100, 100], 44100, gap_ms=0)
        self.assertEqual(starts, [0, 3])   # sample 100 is 2.27 ms in: 3 ms is inside the second speed

    def test_library_dirs(self):
        self.assertEqual(st.library_dirs(None), (st.RECORDINGS, st.MARKERS))
        self.assertEqual(st.library_dirs('own'), (st.RECORDINGS, st.MARKERS))
        for bad in ('../x', 'not-synced', 'a b', ''):
            with self.assertRaises(st.SyncError):
                st.library_dirs(bad)

    def test_library_file_is_not_a_marker_file(self):
        with tempfile.TemporaryDirectory() as d:
            (Path(d) / 'library.txt').write_text('speeds: 75 100\n')
            (Path(d) / 'The Hut Set.txt').write_text('icon: leaf\n')
            self.assertEqual(list(st.find_marker_files(Path(d))), ['the hut set'])

    def test_repo_libraries_parse(self):
        for f in st.MARKERS.glob('*/library.txt'):
            st.parse_library(f.read_text(encoding='utf-8'), str(f))

    def test_wav_frames(self):
        with tempfile.TemporaryDirectory() as d:
            import wave
            path = Path(d) / 'x.wav'
            with wave.open(str(path), 'wb') as w:
                w.setnchannels(1)
                w.setsampwidth(2)
                w.setframerate(8000)
                w.writeframes(b'\0\0' * 1234)
            self.assertEqual(st.wav_frames(path), 1234)


@unittest.skipUnless(shutil.which('ffmpeg'), 'needs ffmpeg')
class SpeedsRender(unittest.TestCase):
    """End to end with a 3 s tone: the tune is slow + gap + original and the starts say where each begins."""

    def render(self, stretch):
        with tempfile.TemporaryDirectory() as d:
            src = Path(d) / 'tone.m4a'
            subprocess.run(['ffmpeg', '-nostdin', '-v', 'error', '-f', 'lavfi', '-i', 'sine=f=440:d=3:r=44100',
                            '-c:a', 'aac', str(src)], check=True)
            audio, starts, total = st.encode_speeds(src, st.Library([50, 100], stretch), Path(d) / 'cache', 96,
                                                    44100)
            stream = st.parse_mp3(audio)
            again = st.encode_speeds(src, st.Library([50, 100], stretch), Path(d) / 'cache', 96, 44100)
        self.assertEqual(again[1:], (starts, total))   # from the cache
        self.assertEqual(starts[0], 0)
        self.assertAlmostEqual(starts[1], 8000, delta=60)               # 6 s slow + 2 s gap
        self.assertAlmostEqual(total / 44100, 11.0, delta=0.06)
        self.assertLess(abs(stream.total_samples - total), 0.05 * 44100)

    def test_atempo(self):
        self.render('atempo')

    def test_adding_a_speed_stretches_only_that_one_and_parallel_matches(self):
        import contextlib, io
        from unittest import mock
        calls, real = [], st.stretch_wav

        def spy(src, dst, percent, how):
            calls.append(percent)
            real(src, dst, percent, how)

        with tempfile.TemporaryDirectory() as d:
            src = Path(d) / 'tone.m4a'
            subprocess.run(['ffmpeg', '-nostdin', '-v', 'error', '-f', 'lavfi', '-i', 'sine=f=440:d=3:r=44100',
                            '-c:a', 'aac', str(src)], check=True)
            cache, three = Path(d) / 'cache', st.Library([50, 75, 100], 'atempo')
            with mock.patch.object(st, 'stretch_wav', spy), contextlib.redirect_stdout(io.StringIO()):
                st.prepare_speeds([src], st.Library([50, 100], 'atempo'), cache, 96, 44100, workers=2)
                st.prepare_speeds([src], three, cache, 96, 44100, workers=2)
                audio, starts, total = st.encode_speeds(src, three, cache, 96, 44100)
            self.assertEqual(calls, [50, 75])                       # 50 % came from the cache the second time
            direct = st.encode_speeds(src, three, Path(d) / 'fresh', 96, 44100)   # no prepare, own cache
        self.assertEqual(direct, (audio, starts, total))
        self.assertEqual(starts[0], 0)
        self.assertAlmostEqual(starts[1], 8000, delta=60)               # 6 s at 50 % + 2 s gap
        self.assertAlmostEqual(starts[2], 14000, delta=60)              # + 4 s at 75 % + 2 s gap
        self.assertAlmostEqual(total / 44100, 17.0, delta=0.08)

    @unittest.skipUnless(shutil.which('rubberband'), 'needs rubberband')
    def test_rubberband(self):
        self.render('rubberband')


class CachePrune(unittest.TestCase):
    """Old cache files go; what any library (own or another board's, both targets) still uses stays; recordings,
    markers and anything outside the cache folder are never touched."""

    def test_prune_keeps_what_is_used_and_nothing_else(self):
        from unittest import mock
        with tempfile.TemporaryDirectory() as d:
            root = Path(d)
            rec, mk, cache = root / 'recordings', root / 'markers', root / 'build-tunes' / 'cache'
            for p, data in ((rec / 'Mine.m4a', b'mine'), (rec / 'dad' / 'Reel.mp3', b'reel'),
                            (rec / 'not-synced' / 'Old.m4a', b'old'), (mk / 'dad' / 'library.txt', b'speeds: 60 100\n'),
                            (cache / 'sub' / 'keep.txt', b'x')):
                p.parent.mkdir(parents=True, exist_ok=True)
                p.write_bytes(data)
            lib, dig = st.Library([60, 100], 'rubberband'), st.file_digest(rec / 'dad' / 'Reel.mp3')
            used = [st._encode_path(rec / 'Mine.m4a', cache, 96, 44100), st._encode_path(rec / 'Mine.m4a', cache, 32, 32000),
                    *st._speeds_paths(dig, lib, cache, 96, 44100), *st._stretch_paths(dig, 60, 'rubberband', 44100, cache)]
            old = [*st._speeds_paths(dig, st.Library([60, 75, 100], 'rubberband'), cache, 96, 44100),
                   *st._stretch_paths(dig, 75, 'rubberband', 44100, cache), cache / 'abc.tmp.mp3',
                   st._encode_path(rec / 'not-synced' / 'Old.m4a', cache, 96, 44100)]
            for p in used + old:
                p.write_bytes(b'12345')
            with mock.patch.object(st, 'ROOT', root), mock.patch.object(st, 'RECORDINGS', rec), \
                    mock.patch.object(st, 'MARKERS', mk):
                self.assertEqual(st.prune_cache(cache), (len(old), 5 * len(old)))
                self.assertEqual(st.prune_cache(cache), (0, 0))
            self.assertTrue(all(p.exists() for p in used))
            self.assertFalse(any(p.exists() for p in old))
            for p in (rec / 'Mine.m4a', rec / 'dad' / 'Reel.mp3', rec / 'not-synced' / 'Old.m4a',
                      mk / 'dad' / 'library.txt', cache / 'sub' / 'keep.txt'):
                self.assertTrue(p.exists(), p)

    def test_unreadable_library_file_prunes_nothing(self):
        from unittest import mock
        with tempfile.TemporaryDirectory() as d:
            root = Path(d)
            rec, mk, cache = root / 'recordings', root / 'markers', root / 'cache'
            for p, data in ((rec / 'dad' / 'Reel.mp3', b'reel'), (mk / 'dad' / 'library.txt', b'speeds: fast\n'),
                            (cache / 'old.mp3', b'x')):
                p.parent.mkdir(parents=True, exist_ok=True)
                p.write_bytes(data)
            with mock.patch.object(st, 'ROOT', root), mock.patch.object(st, 'RECORDINGS', rec), \
                    mock.patch.object(st, 'MARKERS', mk):
                with self.assertRaises(st.SyncError):
                    st.prune_cache(cache)
            self.assertTrue((cache / 'old.mp3').exists())


class Space(unittest.TestCase):
    def test_fat_overhead_for_the_tunes_partition(self):
        # 0xCF0000 / 4096 = 3312 sectors: 1 boot + 4 root dir + 2 FATs x 2 sectors (FAT12) = 9 sectors overhead
        self.assertEqual(st.fat_data_bytes(0xCF0000), (3312 - 9) * 4096)

    def test_files_round_up_to_whole_sectors(self):
        self.assertEqual(st.on_disk(1), 4096)
        self.assertEqual(st.on_disk(4096), 4096)
        self.assertEqual(st.on_disk(4097), 8192)

    def test_sd_layout_stays_inside_fat16_and_fits_the_files(self):
        for sizes in ([10], [3_000_000] * 16, [2_400_000] * 16 + [500_000], [7_000_000] * 60, [480_000_000],
                      [1_900_000_000]):
            clusters, spc = st.sd_layout(sizes)
            self.assertGreaterEqual(clusters, st.FAT16_MIN_CLUSTERS)
            self.assertLessEqual(clusters, st.FAT16_MAX_CLUSTERS)
            cluster = spc * st.SD_SECTOR
            need = sum(-(-n // cluster) for n in sizes)
            self.assertGreaterEqual(clusters, need)
            self.assertLessEqual((clusters - need) * cluster, max(sum(sizes) // 50, 3 << 20) + 4400 * cluster)
        self.assertEqual(st.sd_layout([3_000_000] * 16)[1], 2)   # 48 MB -> 1 KB clusters
        self.assertEqual(st.sd_layout([10])[1], 1)
        with self.assertRaises(st.SyncError):
            st.sd_layout([2_200_000_000])


def read_fat16(img):
    """Independent minimal FAT16 reader (root directory only): {name: bytes}, plus the cluster count FatFs sees."""
    bps, spc, rsvd, nfats, nroot, tot16, _, fatsz = struct.unpack_from('<HBHBHHBH', img, 11)
    tot = tot16 or struct.unpack_from('<I', img, 32)[0]
    assert img[510:512] == b'\x55\xaa' and img[0] == 0xEB and img[54:62] == b'FAT16   '
    root_secs = (nroot * 32 + bps - 1) // bps
    clusters = (tot - (rsvd + nfats * fatsz + root_secs)) // spc
    fat = img[rsvd * bps:(rsvd + fatsz) * bps]
    assert fat == img[(rsvd + fatsz) * bps:(rsvd + 2 * fatsz) * bps]   # both FATs equal
    root = img[(rsvd + nfats * fatsz) * bps:][:root_secs * bps]
    data0 = (rsvd + nfats * fatsz + root_secs) * bps
    files = {}
    for e in range(0, len(root), 32):
        ent = root[e:e + 32]
        if ent[0] == 0:
            break
        if ent[11] & 0x08:
            continue
        name = ent[0:8].decode().rstrip() + '.' + ent[8:11].decode().rstrip()
        c, size = struct.unpack_from('<H', ent, 26)[0], struct.unpack_from('<I', ent, 28)[0]
        out = bytearray()
        while 2 <= c < 0xFFF8:
            off = data0 + (c - 2) * spc * bps
            out += img[off:off + spc * bps]
            c = struct.unpack_from('<H', fat, 2 * c)[0]
        files[name.rstrip('.')] = bytes(out[:size])
    return files, clusters, len(img) == tot * bps


class Fat16Image(unittest.TestCase):
    FILES = [('T01.MP3', bytes(range(256)) * 9), ('T02.MP3', b'x' * 1024), ('T03.MP3', b'\x01' * 1025),
             ('INDEX.BIN', b'TIDX' + b'\0' * 100)]

    def test_files_read_back_and_fatfs_sees_fat16(self):
        clusters, spc = st.sd_layout([len(c) for _, c in self.FILES])
        img = st.fat16_image(self.FILES, clusters, spc)
        files, seen, size_ok = read_fat16(img)
        self.assertEqual(files, dict(self.FILES))
        self.assertEqual(seen, clusters)
        self.assertTrue(size_ok)
        self.assertGreater(seen, st.FAT12_MAX_CLUSTERS)

    def test_bigger_clusters_and_total_over_64k_sectors(self):
        files = [('T01.MP3', b'a' * 3_000_000), ('INDEX.BIN', b'i' * 5000)]
        img = st.fat16_image(files, 30_000, 4)           # 30000 x 2 KB = 61 MB, more than 65535 sectors
        got, seen, size_ok = read_fat16(img)
        self.assertEqual(got, dict(files))
        self.assertEqual(seen, 30_000)
        self.assertTrue(size_ok)

    def test_refuses_what_does_not_fit_or_is_not_8_3(self):
        with self.assertRaises(st.SyncError):
            st.fat16_image([('T01.MP3', b'a' * 3_000_000)], 4400, 1)   # 2.2 MB volume
        with self.assertRaises(ValueError):
            st.fat16_image([('a long name.mp3', b'a')], 4400, 1)

    @unittest.skipUnless(os.environ.get('IDF_PATH'), 'needs the ESP-IDF env (. tools/idf_env.sh)')
    def test_idf_fatfsparse_reads_it(self):
        clusters, spc = st.sd_layout([len(c) for _, c in self.FILES])
        with tempfile.TemporaryDirectory() as d:
            img = Path(d) / 'card.img'
            img.write_bytes(st.fat16_image(self.FILES, clusters, spc))
            parser = Path(os.environ['IDF_PATH']) / 'components' / 'fatfs' / 'fatfsparse.py'
            subprocess.run([sys.executable, str(parser), str(img)], cwd=d, check=True, capture_output=True)
            for name, content in self.FILES:
                # fatfsparse names its output folder after the volume label
                self.assertEqual((Path(d) / 'TUNES' / name).read_bytes(), content, name)


class PlayStarts(unittest.TestCase):
    """Later plays found by tempo (propose_play_starts) on synthetic onset trains: no ffmpeg needed."""
    HOP = st.ONSET_HOP_S

    def train(self, parts, lead_s=3.0):
        """Onset strength: silence for lead_s, then (seconds, beat period) parts of clicks with an off-beat accent."""
        o = [0.0] * int(lead_s / self.HOP)
        for secs, period in parts:
            n = int(secs / self.HOP)
            seg = [0.0] * n
            t = 0.0
            while t < secs:
                i = int(t / self.HOP)
                if i < n:
                    seg[i] = 1.0
                j = int((t + period * 0.66) / self.HOP)
                if j < n:
                    seg[j] = 0.5
                t += period
            o += seg
        return o

    def test_three_plays_each_faster(self):
        o = self.train([(60, 0.60), (40, 0.42), (30, 0.30)])
        starts = st.propose_play_starts(o, 3000)
        self.assertEqual(len(starts), 3)
        self.assertEqual(starts[0], 3000)
        for got, change in zip(starts[1:], (63.0, 103.0)):
            self.assertLess(abs(got / 1000 - (change - st.PLAY_LEAD_S)), 2.5, starts)

    def test_two_plays(self):
        starts = st.propose_play_starts(self.train([(40, 0.55), (30, 0.38)]), 3000)
        self.assertEqual(len(starts), 2, starts)
        self.assertLess(abs(starts[1] / 1000 - (43.0 - st.PLAY_LEAD_S)), 2.5, starts)

    def test_one_steady_tempo_is_one_play(self):
        self.assertEqual(st.propose_play_starts(self.train([(70, 0.5)]), 3000), [3000])

    def test_too_short_for_a_second_play(self):
        self.assertEqual(st.propose_play_starts(self.train([(20, 0.5)]), 3000), [3000])


class Mark(unittest.TestCase):
    def test_tap_time_takes_off_the_delay_and_rounds(self):
        self.assertEqual(mark.tap_to_ms(80000, 15.0, delay_s=0.3), 94700)
        self.assertEqual(mark.tap_to_ms(0, 0.1, delay_s=0.35), 0)

    def test_fits_between_neighbours(self):
        self.assertTrue(mark.fits(90000, 8000, 140000, 200000))
        self.assertFalse(mark.fits(10000, 8000, 140000, 200000))     # too close to play 1
        self.assertFalse(mark.fits(137000, 8000, 140000, 200000))    # too close to the next
        self.assertFalse(mark.fits(200000, 8000, None, 200000))      # past the end
        self.assertTrue(mark.fits(5000, None, None, 200000))


class BoardLink(unittest.TestCase):
    # Same bytes as GOLDEN in tests/host/test_link.c (the firmware's encoder).
    GOLDEN = bytes.fromhex('4b4c691400000001000000000000000200000000000f0010000000e2793255')

    def test_encode_matches_the_firmware(self):
        self.assertEqual(bl.encode('i', struct.pack('<5I', 1, 0, 2, 983040, 16)), self.GOLDEN)

    def test_decoder_skips_log_text_and_bad_frames(self):
        bad = bytearray(self.GOLDEN)
        bad[10] ^= 1
        stream = b'I (786) app: KL volume 8\r\n' + bytes(bad) + self.GOLDEN + b'W (9) KLx' + bl.encode('w', b'abc')
        for step in (1, 5, 4096):
            d, got = bl.Decoder(), []
            for i in range(0, len(stream), step):
                got += d.feed(stream[i:i + step])
            self.assertEqual(got, [('i', self.GOLDEN[7:27]), ('w', b'abc')])

    def test_write_order_ends_with_sector_0_and_covers_every_sector_once(self):
        for n in (1, 2, 64, 65, 129, 1000):
            pieces = bl.write_order(n)
            self.assertEqual(pieces[-1], (0, 1))
            covered = sorted(s for first, count in pieces for s in range(first, first + count))
            self.assertEqual(covered, list(range(n)))
            self.assertTrue(all(0 < c <= bl.MAX_SECTORS for _, c in pieces))


if __name__ == '__main__':
    unittest.main()
