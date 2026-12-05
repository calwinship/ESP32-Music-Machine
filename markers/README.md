# Play start times

One file per tune: `markers/<tune title>.txt`, where the title is the recording's file name without `.m4a`
(spaces at the ends don't matter, nor does upper/lower case). Each line is the time one play of the tune starts,
slowest first, as `m:ss.s` (or plain seconds). `#` starts a comment.

```
# Sporting Paddy
0:07.4
1:25.0
2:22.3
```

- Times must increase and fall inside the recording; `./sync-tunes` stops with the file and line number otherwise.
- At most 8 start times. A tune with no file plays from 0:00.
- You don't have to make these files. When a recording has none, `./sync-tunes` guesses where each play starts
  (play 1 from the first sustained sound, later plays from the change in tempo) and writes the file. It never changes
  a file that already exists.
- To check or fix the times by ear: `./mark "<title>"` (or `./mark "<title>" --all` to tap them all from the
  beginning). It asks before saving and keeps the icon and colour lines. Then run `./sync-tunes`.
- You can still edit a file by hand (play the recording in QuickTime and read the position); run `./sync-tunes` after.

## Theme (optional)

Two more lines set how the tune looks on the board:

```
icon: leaf
colour: #2EC4B6
```

- `icon:` is a name from `tools/icons.txt` (54 to choose from). Without it the tune shows a music note.
- `colour:` is `#RRGGBB`; it tints the icon and the glow behind it. Without it the tune gets a bright colour picked
  from its title, the same every time.
- Run `./sync-tunes` after changing either.

A third optional line names who plays it; it shows under the title on the board:

```
artist: Sharon Shannon
```

Without it, sync-tunes uses the recording's own artist tag (bought tracks have one, voice memos don't). An empty
`artist:` line shows none.

## Sets of two

`markers/sets.txt` pairs tunes that are played together, one pair per line:

```
Clare Jig + Nóra Chríonna
```

- Write each title exactly as its recording is named (case and spaces don't matter; "The", "Jig" and the kind of
  apostrophe do). A tune can be in one pair only.
- A pair whose recording isn't there yet is fine: `./sync-tunes` lists it as waiting and uses it once it is.
- On the board, a paired tune's list page has Single | Set. In a set, the tune you chose plays first: its slow play,
  then its partner's slow play, then both medium plays, and so on. If the two have different numbers of plays, the
  set uses as many as both have (first with first, last with last).
- Run `./sync-tunes` after changing the file.

## Another board's tunes (`--library`)

A second board (Dad's) gets its own folder of recordings and markers:

- `recordings/scottish_tunes/`: the tracks (`.mp3` or `.m4a`; the file name is the title shown, so rename
  `Artist - Title (SPOTISAVER).mp3` to `Title.mp3`).
- `markers/scottish_tunes/library.txt`: how its tunes are made:

  ```
  speeds: 60 75 100
  stretch: rubberband
  ```

  Each recording becomes one tune: the whole track slowed to 60 %, then to 75 % (same pitch), then the original,
  with 2 s of silence between. The board shows them as Slow, Medium and Fast (2 speeds: Slow and Fast). Start times
  are worked out exactly, so there is nothing to mark. 75 % with Rubber Band won a blind listening test
  (2026-12-03); 60 % added at the user's request (2026-12-04). Needs `brew install rubberband`.
- `markers/scottish_tunes/<title>.txt` is optional and may only set `icon:`, `colour:` and `artist:`.
- `./sync-tunes --library scottish_tunes` writes them to the SD card of the board that is plugged in, so check
  which board it is. `./sync-tunes` alone still writes your own tunes.

## Several libraries on one board, new libraries, pictures

- `./sync-tunes --library own --library scottish_tunes` puts both on one card (`own` = your tunes in
  `recordings/` + `markers/`). The board then shows the libraries first when you swipe down. Each library's name in
  that picker comes from `name:` in its `library.txt` (default: "My tunes", or the folder name, e.g. "Scottish
  tunes"). A `library.txt` may hold only a `name:` (then its recordings play as they are, with marker files, like
  yours).
- `./sync-tunes --new-library NAME` makes `recordings/NAME/` and `markers/NAME/library.txt` (a template to edit).
- `markers/test/` is a 3-tune test library (two of them a set) for quick checks: `./sync-tunes --library test` takes
  about 20 s. Afterwards, sync the real library back.
- **Pictures.** A tune shows a round picture instead of its icon if there is one: `markers/<library>/<title>.jpg`
  (or `.png`, `.webp`; tracked in git), else the same next to the recording, else the recording's own cover art (bought
  tracks usually have one). `./sync-tunes ... --preview-images` writes a page showing them on a mock of the screen
  at three sizes, without touching the board. Pictures go on the SD card only.
