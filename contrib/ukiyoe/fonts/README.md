# Fonts

Ukiyo-e draws text from bitmap fonts only: there is no outline
rasterizer at run time. Every font is compiled at build time by
`tools/ukfontc` into a `.ukf` file in `build/fonts/` (installed in
`share/ukiyoe/fonts/`), which the server and clients map read-only.

## The faces and the fallback chain

| Face | Files | Sizes | Covers |
|---|---|---|---|
| Noto Sans 2.015 | `notosans-{regular,bold}-PX.ukf`, from the strikes in this directory | 11, 13, 16, 20 px | Latin, Greek, Cyrillic (2875 characters), kerned |
| Noto Sans CJK JP 2.004 | `notosanscjk-{regular,bold}-PX.ukf`, from `notosanscjk-strikes.tar.xz` here | 11, 13, 16, 20 px | Every BMP character it maps (42,220): CJK, kana, Hangul, many symbols, U+FFFD |
| GNU Unifont 18.0.02 | `unifont.ukf`, from `third_party/unifont/*.bdf` | 16 px | The rest of the BMP |
| Unifont, upper planes | `unifont-upper.ukf`, from `third_party/unifont/*.hex` | 16 px | Planes 1, 2, 3 and 14 (65,115 glyphs) |

At every size the server's default chain is **Noto Sans, Noto Sans CJK,
Unifont, Unifont upper planes**; the bold chain is bold Noto Sans, bold
Noto Sans CJK, then the regular chain. A character is drawn by the first
font in the chain that has it, so Latin text is Noto Sans at the size,
CJK is Noto Sans CJK at the size, and only what neither has comes from
Unifont at its 16 px design (8 or 16 pixels wide, on the same baseline).
13 px is the default size the server announces (`--ui-size` changes it).

**What can be drawn** is decided by the text layout before any font
(`src/common/uk_text.c`): left-to-right scripts that need no shaping.
Latin, Greek, Cyrillic, CJK, kana, Bopomofo, precomposed Hangul,
punctuation and symbols in the BMP; beyond it Linear B and the Aegean
and ancient symbols, Old Italic, Gothic, Deseret, mathematical letters,
game symbols, pictographs and emoji, legacy computing symbols, and the
CJK extensions. Emoji are Unifont's monochrome glyphs, one per code
point: sequences (ZWJ, skin tones, flags) are not joined, and variation
selectors are ignored. Everything else, including right-to-left and
shaping scripts (Hebrew, Arabic, Indic, Thai), becomes U+FFFD.

**Licenses.** All faces are under the SIL Open Font License 1.1. The
compiled files are Modified Versions and are installed with their
licenses: `OFL-1.1.txt` (Unifont), `NotoSans-OFL.txt`,
`NotoSansCJK-OFL.txt`. Provenance and hashes are in
`third_party/README.md`.

## Noto Sans: the prerendered strikes

The UI face: Noto Sans at 11, 13, 16 and 20 px, regular and bold, rendered to 1-bit
bitmaps by `tools/ukttfc` from `third_party/noto/` and kept here so that
building Ukiyo-e needs no FreeType.

| File | Contents |
|---|---|
| `notosans-regular-PX.bdf`, `notosans-bold-PX.bdf` | The glyphs at PX pixels: every Basic Multilingual Plane character the font maps (2875), as BDF |
| `notosans-regular-PX.kern`, `notosans-bold-PX.kern` | Pair kerning from the font's GPOS table between Latin, Greek and Cyrillic letters, digits and punctuation, scaled to PX and rounded (pairs rounding to 0 are left out) |

The sizes are `UKIYOE_UI_SIZES` in `CMakeLists.txt`; `UKIYOE_UI_PX` (13)
is the default the server announces.

At build time `tools/ukfontc` compiles each pair into a `.ukf`.

**How they are made.** FreeType's hinted monochrome rasterizer
(`FT_LOAD_TARGET_MONO`) with the fonts' own TrueType hinting. Ascent and
descent are the hinted line metrics: 12 + 4 at 11 px, 14 + 4 at 13 px,
18 + 5 at 16 px and 22 + 6 at 20 px. Combining marks keep no advance and are centered on the pen, so the text layout centers them
over their base. These files were made with FreeType 2.13.3; another
FreeType version may hint a few glyphs differently.

**Regenerating.** With FreeType's development package installed:

```sh
cmake --build build --target ukiyoe_regenerate_strikes
```

Then rebuild, run the tests, and look at the goldens that use the UI face
(`tests/golden/fonts.ppm`, `tests/golden/font_sizes.ppm`) before
committing.

**License.** These are a Modified Version of Noto Sans under the SIL Open
Font License 1.1; see `third_party/noto/OFL.txt` and
`third_party/README.md`.

## Noto Sans CJK

`notosanscjk-strikes.tar.xz` holds Noto Sans CJK JP, regular and bold, at
the same four sizes: `notosanscjk-STYLE-PX.bdf` and `.kern` for each, made
by `ukttfc` like the Noto Sans strikes (these are CFF fonts, so with
their PostScript hints rather than TrueType hinting). They are kept as one xz archive
because the BDF would be 54 MB; the archive is 6 MB, and the build unpacks
it into `build/cjk-strikes/` (with `cmake -E tar`, so no other tool is
needed) before `ukfontc` compiles each strike.

- **Every BMP character the font maps:** 42,220, the same at every size
  and in both weights. Ideographs, kana and fullwidth forms advance one em
  (the pixel size); Hangul about 0.92 em.
- **Line metrics are Noto Sans's at the size**, read from
  `notosans-regular-PX.bdf`, so a line mixing the two faces keeps the same
  baseline and height.
- **Fallback order** (the server's defaults): Noto Sans, Noto Sans CJK,
  Unifont; bold is bold Noto Sans, bold Noto Sans CJK, then that chain. So
  Latin, Greek and Cyrillic come from Noto Sans; CJK and the many symbols
  Noto Sans lacks (arrows, circled numbers, U+FFFD) from Noto Sans CJK at
  the size; what neither has (braille, for example) from Unifont at 16 px.
- **At 11 px** complex ideographs lose detail, and bold more so: the
  outlines are not designed for so few pixels.

**Regenerating.** With FreeType's development package installed:

```sh
cmake --build build --target ukiyoe_regenerate_cjk_strikes
```

This downloads the pinned outline fonts (about 33 MB, checked by SHA-256;
see `third_party/README.md`) into `build/noto-cjk/`, prerenders the eight
strikes and writes the archive with fixed timestamps, so regenerating
with the same FreeType reproduces it byte for byte. Rebuild, run the tests
and look at `tests/golden/font_sizes.ppm` before committing.

## Unifont

GNU Unifont is vendored unmodified in `third_party/unifont/`: the Basic
Multilingual Plane as BDF, and the upper planes as `.hex`, the form GNU
publishes them in (`ukfontc` reads both). The combining list,
`unifont-combining-18.0.02.txt`, covers every plane: its marks get no
advance and the offset Unifont gives them. The upper planes become a
font of their own, `unifont-upper.ukf`, last in the chain; the
private-use planes (ConScript) are not included.

Nothing here needs regenerating: a new Unifont release is vendored by
replacing the files in `third_party/unifont/` and `UKIYOE_UNIFONT_VERSION`
in `CMakeLists.txt`, after checking GNU's signatures.
