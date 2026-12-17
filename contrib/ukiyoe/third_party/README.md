# Third-party sources

Ukiyo-e's own code is MIT licensed. The files in this directory are
vendored, unmodified, under their own licences (for Noto Sans CJK, only
the licence: its fonts are downloaded when needed; Misc Fixed's glyphs
are converted to C). Except `misc-fixed/`, which `ukdm` compiles in,
they are inputs to build-time tools only; nothing else here is linked
into Ukiyo-e's code.

## `unifont/`: GNU Unifont 18.0.02

| File | Source |
|---|---|
| `unifont-18.0.02.bdf` | `unifont-18.0.02.bdf.gz`, decompressed |
| `unifont-combining-18.0.02.txt` | `unifont-combining-18.0.02.txt` (all planes) |
| `unifont_upper-18.0.02.hex` | `font/precompiled/unifont_upper-18.0.02.hex` in `unifont-18.0.02.tar.gz` (the upper planes are published as `.hex` and `.otf` only) |
| `OFL-1.1.txt`, `COPYING.unifont` | `unifont-18.0.02.tar.gz` |

Downloaded from <https://ftp.gnu.org/gnu/unifont/unifont-18.0.02/>. The
`.bdf.gz` and the tarball were checked against their GNU signatures (key
`95D2E9AB8740D8046387FD151A09227B1F435A33`, Paul Hardy).

SHA-256:

```
3d73068bacf35522cd5f6d13bdc7491f933e320a7c04662162b61b05700085aa  unifont-18.0.02.bdf.gz
3a57d60d5824ee760dcfb6d3c3b0927454633addd144f1815e5eaddad6c162c2  unifont-18.0.02.bdf
a36f000d6f465880a285c0b9aa45bcbed66fb9a217e9d593efc81e8b7066f8c7  unifont-18.0.02.tar.gz
5e18ef7446e63af3997d252268cd1b462c9962fb1038c45eb21aa6f872ebda59  unifont_upper-18.0.02.hex
d2372351ad05b050b7ceb41ee894961a33e6fdd6cf0201c4896aef2e55cf1bd0  unifont-combining-18.0.02.txt
```

**Licence.** Unifont's glyphs are dual-licensed under the SIL Open Font
License 1.1 and GPLv2+ with the GNU font embedding exception (the jiskan16
glyphs are public domain); see `COPYING.unifont`. **Ukiyo-e uses Unifont
under the OFL 1.1** (`OFL-1.1.txt`). The compiled `unifont.ukf` produced by
`tools/ukfontc` is a modified version of the font under the OFL and must
be distributed under the OFL, with `OFL-1.1.txt`; so is
`unifont-upper.ukf`, compiled from the `.hex`. It keeps the name
"Unifont"; Unifont declares no Reserved Font Name.

## `noto/`: Noto Sans 2.015

| File | Source |
|---|---|
| `NotoSans-Regular.ttf` | `NotoSans/hinted/ttf/NotoSans-Regular.ttf` in `NotoSans-v2.015.zip` |
| `NotoSans-Bold.ttf` | `NotoSans/hinted/ttf/NotoSans-Bold.ttf` in `NotoSans-v2.015.zip` |
| `OFL.txt` | `OFL.txt` in `NotoSans-v2.015.zip` |

Downloaded from
<https://github.com/notofonts/latin-greek-cyrillic/releases/download/NotoSans-v2.015/NotoSans-v2.015.zip>
(the release of 2024-11-20). The hinted TrueType files are used because
their hinting gives clean monochrome rendering at small sizes.

SHA-256:

```
0c34df072a3fa7efbb7cbf34950e1f971a4447cffe365d3a359e2d4089b958f5  NotoSans-v2.015.zip
478c558ea716033cd60c03438f628dfa75694dcf6b5f6d505a2f05fd2b4f3823  NotoSans-Regular.ttf
1df075a380fc7cb898acf64c1f7b3b4dd780de3caa860178bf929de35817a913  NotoSans-Bold.ttf
cee9892f9f0cc8fe882c9e9537ee6a89621d86ee7ceaf70b02e2b2b1c25c061a  OFL.txt
```

**Licence.** SIL Open Font License 1.1, "Copyright 2022 The Noto Project
Authors". **No Reserved Font Name is declared** (the copyright line in
`OFL.txt` names none), so the prerendered strikes may keep the name
"Noto Sans". They are bitmap renderings, which the OFL counts as a
Modified Version: `fonts/*.bdf`, `fonts/*.kern` and the compiled
`notosans-*.ukf` are distributed under the OFL 1.1 with this `OFL.txt`
(installed as `NotoSans-OFL.txt`).

The TrueType files are inputs to `tools/ukttfc` only, which needs
FreeType and is optional; see `fonts/README.md`.

## `noto-cjk/`: Noto Sans CJK 2.004 (licence only)

| File | Source |
|---|---|
| `LICENSE` | `LICENSE` at tag `Sans2.004` of <https://github.com/notofonts/noto-cjk> |

The outline fonts, `NotoSansCJKjp-Regular.otf` and `NotoSansCJKjp-Bold.otf`
(about 16 MB each: the static OpenType fonts, Japanese default glyphs),
are **not vendored**. The `ukiyoe_regenerate_cjk_strikes` target
downloads them with `tools/fetch_noto_cjk.cmake` from
`https://github.com/notofonts/noto-cjk/raw/Sans2.004/Sans/OTF/Japanese/`,
pinned by tag and checked against these hashes:

```
68a3fc98800b2a27b371f2fb79991daf3633bd89309d4ffaa6946fd587f375b5  NotoSansCJKjp-Regular.otf
e53dcb0dcb2922e45d01aae1ebd2f382bb81d4229b18b6b883bd170678af1f76  NotoSansCJKjp-Bold.otf
6a73f9541c2de74158c0e7cf6b0a58ef774f5a780bf191f2d7ec9cc53efe2bf2  LICENSE
```

**Licence.** SIL Open Font License 1.1, "Copyright 2014-2021 Adobe
(http://www.adobe.com/). Noto is a trademark of Google Inc." (the fonts'
copyright notice). **No Reserved Font Name is declared**, so the
prerendered strikes may keep the name "Noto Sans CJK". They are a
Modified Version under the OFL: `fonts/notosanscjk-strikes.tar.xz` and
the compiled `notosanscjk-*.ukf` are distributed under the OFL 1.1 with
this `LICENSE` (installed as `NotoSansCJK-OFL.txt`).

## `misc-fixed/`: X.Org Misc Fixed 8x13, ASCII

| File | Source |
|---|---|
| `ascii8x13.h` | the 95 ASCII glyphs of `8x13.bdf` (ISO10646-1 Misc Fixed medium, revision 1.57) in `font-misc-misc-1.1.3.tar.xz`, as a C array |

Downloaded from
<https://www.x.org/releases/individual/font/font-misc-misc-1.1.3.tar.xz>.
Unlike the others, this file is compiled into a program: `ukdm`'s login
panel draws its text with it, as Belka's console does.

**Licence.** Public domain ("Public domain font. Share and enjoy.").

## `unicode/`: Unicode Character Database 18.0.0

| File | Source |
|---|---|
| `UnicodeData.txt` | <https://www.unicode.org/Public/18.0.0/ucd/UnicodeData.txt> |
| `LICENSE.txt` | <https://www.unicode.org/license.txt> (Unicode License v3) |

SHA-256:

```
0736451de439ae7baf1425136617da495e09ee5afbe6e394374db7009ea08950  UnicodeData.txt
```

Used by `tools/ukunigen` to generate the combining-mark and composition
tables.
