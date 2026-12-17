# NugBook

An EPUB trimmer and native ebook reader for **Nugget Linux (`nugdesk`)**, built for compact Macs (including Mac SE with Radius accelerator + BlueSCSI SD card).

## 1. Trimming EPUBs (`epubtrim.py`)

Strip images, embedded fonts, CSS, scripts, and markup bloat from large EPUB 2/3 files into a minimal, valid EPUB 2:

```sh
python3 epubtrim.py ../testbooks/project_hail_mary.epub project_hail_mary_trimmed.epub --stats
```

Options:
- `--max-chapter-kb 48` — split oversized chapters on paragraph boundaries (default: 48 KB uncompressed).
- `--store` — store entries uncompressed (larger file, instant zero-CPU chapter loads).
- `--ascii` — pre-transliterate Unicode punctuation/accents to ASCII (optional; `NugBook` also transliterates UTF-8 on the fly).
- `--stats` — print per-chapter size breakdown.

## 2. Building `NugBook`

Requires the Nugget Linux Docker toolchain (`macplus-build` or `nugget-sdk`):

```sh
# Standard 68000 build (runs on stock Mac Plus/SE/Classic, Lisa, and Radius 68020)
make app

# 68020-optimized build for Mac SE + Radius accelerator
make radius

# Host-side C core tests (ASan + UBSan)
make test
```

Copy the resulting `NugBook` binary into your Nugget HD's `Applications` folder (or `/apps`) and place trimmed `.epub` files on your BlueSCSI SD card (`/root/Books/` or an HFS volume).

## 3. Controls

| Input | Action |
|---|---|
| Double-click / `Return` (in Library) | Open selected book where you left off |
| `Cmd-W` / Close box / `< Library` | Close book and return to Library |
| Drag mouse / double-click (in Reader) | Select text / select word (I-beam cursor) |
| `Cmd-C` (`Edit > Copy`) | Copy selected text to `/tmp/.clipboard` |
| `Cmd-H` (`Notes > Highlight Selection`) | Save persistent highlight on selected text |
| `Cmd-B` (`Notes > Add Bookmark`) | Bookmark current page or selection |
| `Cmd-L` (`Notes > Bookmarks & Highlights...`) | Jump to or delete saved bookmarks & highlights |
| `Space` / `Right` / `j` / `PgDn` | Next page |
| `Backspace` / `Left` / `k` / `PgUp` | Previous page |
| `Up` / `Down` / scrollbar | Scroll line-by-line or drag |
| `[` / `]` | Previous / Next chapter |
| `Cmd-T` or `t` | Table of Contents |
| `Cmd-O` | Open Book browser (`/root`, HFS disk, or `/tmp`) |
| `Cmd-I` | Book Info |
| `Cmd-D` or `d` | Toggle Dark Mode |
| `1` – `4` (or `View` menu) | Switch font (`6x10`, `6x13`, `7x14`, `8x16`) |
