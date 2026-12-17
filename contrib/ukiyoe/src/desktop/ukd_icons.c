/* SPDX-License-Identifier: MIT */
/*
 * ukd_icons.c - the desktop's icons, drawn for Ukiyo-e (nothing is copied
 * from another desktop). Each is a character bitmap: one character per
 * pixel, '.' clear and the rest colours from the palette below, so the
 * pictures can be read and changed here as they are.
 */
#include "ukd_icons.h"

#include <string.h>

static const struct { char c; uint32_t rgb; } palette[] = {
    { 'k', 0x1E1E28 }, /* outline */
    { 'w', 0xFFFFFF }, { 'l', 0xE6E6EA }, { 'g', 0xBCBCC4 },
    { 'd', 0x7C7C86 }, { 'D', 0x50505A },             /* greys */
    { 'y', 0xFAE9A8 }, { 'Y', 0xEACB62 }, { 'o', 0xB48C34 },
    { 'O', 0x7A5C1C },                                 /* folder */
    { 'b', 0xAFC8EA }, { 'B', 0x5A80BE }, { 'n', 0x2A3E72 }, /* blues */
    { 's', 0xCFE4F8 }, { 'e', 0x62A862 }, { 'E', 0x337A40 },
    { 'u', 0xF2B444 },                                 /* picture */
    { 't', 0x8C9AB2 }, /* lines of text */
    { 'c', 0x7FE0B8 }, /* prompt */
    { 'r', 0xC44A40 },
    { 'a', 0xD2A06A }, { 'A', 0x9A6A3A }, { 'z', 0x6A4424 }, /* carton */
};

static const char *const folder_32[32] = {
    "................................",
    "................................",
    "................................",
    "................................",
    "..kkkkkkkkkkk...................",
    ".kYyyyyyyyyyyk..................",
    ".koooooooooooooooooooooooooooo..",
    ".koooooooooooooooooooooooooooo..",
    ".koooooooooooooYYYYYYYYYYYYYYk..",
    ".koooooooooooooooooooooooooook..",
    ".kkkkkkkkkkkkkkkkkkkkkkkkkkkkk..",
    ".kywwwwwwwwwwwwwwwwwwwwwwwwwwk..",
    ".kyyyyyyyyyyyyyyyyyyyyyyyyyyyk..",
    ".kyyyyyyyyyyyyyyyyyyyyyyyyyyyk..",
    ".kyYYYYYYYYYYYYYYYYYYYYYYYYYYk..",
    ".kyYYYYYYYYYYYYYYYYYYYYYYYYYYk..",
    ".kyYYYYYYYYYYYYYYYYYYYYYYYYYYk..",
    ".kyYYYYYYYYYYYYYYYYYYYYYYYYYYk..",
    ".kyYYYYYYYYYYYYYYYYYYYYYYYYYYk..",
    ".kyYYYYYYYYYYYYYYYYYYYYYYYYYYk..",
    ".kyYYYYYYYYYYYYYYYYYYYYYYYYYYk..",
    ".kyYYYYYYYYYYYYYYYYYYYYYYYYYYk..",
    ".kyYYYYYYYYYYYYYYYYYYYYYYYYYYk..",
    ".kyYYYYYYYYYYYYYYYYYYYYYYYYYYk..",
    ".koooooooooooooooooooooooooook..",
    ".koooooooooooooooooooooooooook..",
    ".koooooooooooooooooooooooooook..",
    ".kkkkkkkkkkkkkkkkkkkkkkkkkkkkk..",
    "................................",
    "................................",
    "................................",
    "................................",
};

static const char *const folder_16[16] = {
    "................",
    "................",
    ".kkkkk..........",
    "kYYYYYooooooooo.",
    "kYYYYYoooooooook",
    "kkkkkkkkkkkkkkkk",
    "kyyyyyyyyyyyyyyk",
    "kyYYYYYYYYYYYYYk",
    "kyYYYYYYYYYYYYYk",
    "kyYYYYYYYYYYYYYk",
    "kyYYYYYYYYYYYYYk",
    "kyYYYYYYYYYYYYYk",
    "kooooooooooooook",
    "kkkkkkkkkkkkkkkk",
    "................",
    "................",
};

static const char *const document_32[32] = {
    "................................",
    ".....kkkkkkkkkkkkkkk............",
    ".....kwwwwwwwwwwwwwkk...........",
    ".....kwwwwwwwwwwwwwklk..........",
    ".....kwwwwwwwwwwwwwkllk.........",
    ".....kwwwwwwwwwwwwwklllk........",
    ".....kwwwwwwwwwwwwwkllllk.......",
    ".....kwwwwwwwwwwwwwklllllk......",
    ".....kwwwwwwwwwwwwwkkkkkkkk.....",
    ".....kwwwwwwwwwwwwwwwwwwwlk.....",
    ".....kwwwwwwwwwwwwwwwwwwwlk.....",
    ".....kwwwwwwwwwwwwwwwwwwwlk.....",
    ".....kwwwwwwwwwwwwwwwwwwwlk.....",
    ".....kwwwwwwwwwwwwwwwwwwwlk.....",
    ".....kwwwwwwwwwwwwwwwwwwwlk.....",
    ".....kwwwwwwwwwwwwwwwwwwwlk.....",
    ".....kwwwwwwwwwwwwwwwwwwwlk.....",
    ".....kwwwwwwwwwwwwwwwwwwwlk.....",
    ".....kwwwwwwwwwwwwwwwwwwwlk.....",
    ".....kwwwwwwwwwwwwwwwwwwwlk.....",
    ".....kwwwwwwwwwwwwwwwwwwwlk.....",
    ".....kwwwwwwwwwwwwwwwwwwwlk.....",
    ".....kwwwwwwwwwwwwwwwwwwwlk.....",
    ".....kwwwwwwwwwwwwwwwwwwwlk.....",
    ".....kwwwwwwwwwwwwwwwwwwwlk.....",
    ".....kwwwwwwwwwwwwwwwwwwwlk.....",
    ".....kwwwwwwwwwwwwwwwwwwwlk.....",
    ".....kwwwwwwwwwwwwwwwwwwwlk.....",
    ".....kwwwwwwwwwwwwwwwwwwwlk.....",
    ".....kllllllllllllllllllllk.....",
    ".....kkkkkkkkkkkkkkkkkkkkkk.....",
    "................................",
};

static const char *const document_16[16] = {
    "..kkkkkkkkk.....",
    "..kwwwwwwwkk....",
    "..kwwwwwwwklk...",
    "..kwwwwwwwkkkk..",
    "..kwwwwwwwwwwk..",
    "..kwwwwwwwwwwk..",
    "..kwwwwwwwwwwk..",
    "..kwwwwwwwwwwk..",
    "..kwwwwwwwwwwk..",
    "..kwwwwwwwwwwk..",
    "..kwwwwwwwwwwk..",
    "..kwwwwwwwwwwk..",
    "..kwwwwwwwwwwk..",
    "..kwwwwwwwwwwk..",
    "..kllllllllllk..",
    "..kkkkkkkkkkkk..",
};

static const char *const text_32[32] = {
    "................................",
    ".....kkkkkkkkkkkkkkk............",
    ".....kwwwwwwwwwwwwwkk...........",
    ".....kwwwwwwwwwwwwwklk..........",
    ".....kwwwwwwwwwwwwwkllk.........",
    ".....kwwtttttttwwwwklllk........",
    ".....kwwwwwwwwwwwwwkllllk.......",
    ".....kwwwwwwwwwwwwwklllllk......",
    ".....kwwtttttttttwwkkkkkkkk.....",
    ".....kwwwwwwwwwwwwwwwwwwwlk.....",
    ".....kwwwwwwwwwwwwwwwwwwwlk.....",
    ".....kwwtttttttttttttttwwlk.....",
    ".....kwwwwwwwwwwwwwwwwwwwlk.....",
    ".....kwwwwwwwwwwwwwwwwwwwlk.....",
    ".....kwwtttttttttttttttttlk.....",
    ".....kwwwwwwwwwwwwwwwwwwwlk.....",
    ".....kwwwwwwwwwwwwwwwwwwwlk.....",
    ".....kwwtttttttttttttwwwwlk.....",
    ".....kwwwwwwwwwwwwwwwwwwwlk.....",
    ".....kwwwwwwwwwwwwwwwwwwwlk.....",
    ".....kwwtttttttttttttttttlk.....",
    ".....kwwwwwwwwwwwwwwwwwwwlk.....",
    ".....kwwwwwwwwwwwwwwwwwwwlk.....",
    ".....kwwttttttttttttttttwlk.....",
    ".....kwwwwwwwwwwwwwwwwwwwlk.....",
    ".....kwwwwwwwwwwwwwwwwwwwlk.....",
    ".....kwwttttttttttwwwwwwwlk.....",
    ".....kwwwwwwwwwwwwwwwwwwwlk.....",
    ".....kwwwwwwwwwwwwwwwwwwwlk.....",
    ".....kllllllllllllllllllllk.....",
    ".....kkkkkkkkkkkkkkkkkkkkkk.....",
    "................................",
};

static const char *const text_16[16] = {
    "..kkkkkkkkk.....",
    "..kwwwwwwwkk....",
    "..kwwwwwwwklk...",
    "..kwttttwwkkkk..",
    "..kwwwwwwwwwwk..",
    "..kwtttttttwwk..",
    "..kwwwwwwwwwwk..",
    "..kwttttttttwk..",
    "..kwwwwwwwwwwk..",
    "..kwttttttwwwk..",
    "..kwwwwwwwwwwk..",
    "..kwttttttttwk..",
    "..kwwwwwwwwwwk..",
    "..kwtttttwwwwk..",
    "..kllllllllllk..",
    "..kkkkkkkkkkkk..",
};

static const char *const image_32[32] = {
    "................................",
    "................................",
    "................................",
    "................................",
    ".kkkkkkkkkkkkkkkkkkkkkkkkkkkkkk.",
    ".kwwwwwwwwwwwwwwwwwwwwwwwwwwwAk.",
    ".kwaaaaaaaaaaaaaaaaaaaaaaaaaaAk.",
    ".kwaDDDDDDDDDDDDDDDDDDDDDDDDaAk.",
    ".kwaDssssssssssssssssssssssDaAk.",
    ".kwaDssssssssssssssssssssssDaAk.",
    ".kwaDssssssssssssssuuuuusssDaAk.",
    ".kwaDssssssssssssssuuuuusssDaAk.",
    ".kwaDssssssssssssssuuuuusssDaAk.",
    ".kwaDssssssEsssssssuuuuusssDaAk.",
    ".kwaDsssssEEEssssssuuuuusssDaAk.",
    ".kwaDsssEEEEEEEssssssssssssDaAk.",
    ".kwaDsEEEEEEEEEEEssssssssssDaAk.",
    ".kwaDEEEEEEEEEEEEEEssesssssDaAk.",
    ".kwaDEEEEEEEEEEEEEEeeeeeEEEDaAk.",
    ".kwaDEEEEEEEEEEEEeeeeeeeeeEDaAk.",
    ".kwaDEEEEEEEEEEeeeeeeeeeeeeDaAk.",
    ".kwaDeeeeeeeeeeeeeeeeeeeeeeDaAk.",
    ".kwaDeeeeeeeeeeeeeeeeeeeeeeDaAk.",
    ".kwaDeeeeeeeeeeeeeeeeeeeeeeDaAk.",
    ".kwaDDDDDDDDDDDDDDDDDDDDDDDDaAk.",
    ".kwaaaaaaaaaaaaaaaaaaaaaaaaaaAk.",
    ".kAAAAAAAAAAAAAAAAAAAAAAAAAAAAk.",
    ".kkkkkkkkkkkkkkkkkkkkkkkkkkkkkk.",
    "................................",
    "................................",
    "................................",
    "................................",
};

static const char *const image_16[16] = {
    "................",
    "kkkkkkkkkkkkkkkk",
    "kaaaaaaaaaaaaaak",
    "kaDDDDDDDDDDDDak",
    "kaDssssssssssDak",
    "kaDssssssuussDak",
    "kaDssEsssuussDak",
    "kaDsEEEssssssDak",
    "kaDEEEEEssessDak",
    "kaDEEEEEeeeeeDak",
    "kaDeeeeeeeeeeDak",
    "kaDeeeeeeeeeeDak",
    "kaDDDDDDDDDDDDak",
    "kaaaaaaaaaaaaaak",
    "kkkkkkkkkkkkkkkk",
    "................",
};

static const char *const program_32[32] = {
    "................................",
    "................................",
    "................................",
    "................................",
    "..kkkkkkkkkkkkkkkkkkkkkkkkkkkk..",
    "..kbbbbbbbbbbbbbbbbbbbbbbbbbbkd.",
    "..kBkkkkBBBBBBBBBBBBBBBBkkkkBkd.",
    "..kBkllkBBBBBBBBBBBBBBBBkllkBkd.",
    "..kBkkkkBBBBBBBBBBBBBBBBkkkkBkd.",
    "..kBBBBBBBBBBBBBBBBBBBBBBBBBBkd.",
    "..kkkkkkkkkkkkkkkkkkkkkkkkkkkkd.",
    "..knnnnnnnnnnnnnnnnnnnnnnnnnnkd.",
    "..knnnnnnnnnnnnnnnnnnnnnnnnnnkd.",
    "..knnnnnnnnnnnnnnnnnnnnnnnnnnkd.",
    "..knnnnccnnnnnnnnnnnnnnnnnnnnkd.",
    "..knnnnnccnnnnnnnnnnnnnnnnnnnkd.",
    "..knnnnnnccnnnnnnnnnnnnnnnnnnkd.",
    "..knnnnnnnccnnnnnnnnnnnnnnnnnkd.",
    "..knnnnnnccnnnnnnnnnnnnnnnnnnkd.",
    "..knnnnnccnnnnnnnnnnnnnnnnnnnkd.",
    "..knnnnccnnnnnnnnnnnnnnnnnnnnkd.",
    "..knnnnnnnnnncccccccnnnnnnnnnkd.",
    "..knnnnnnnnnncccccccnnnnnnnnnkd.",
    "..knnnnnnnnnnnnnnnnnnnnnnnnnnkd.",
    "..knnnnnnnnnnnnnnnnnnnnnnnnnnkd.",
    "..knnnnnnnnnnnnnnnnnnnnnnnnnnkd.",
    "..knnnnnnnnnnnnnnnnnnnnnnnnnnkd.",
    "..kkkkkkkkkkkkkkkkkkkkkkkkkkkkd.",
    "...dddddddddddddddddddddddddddd.",
    "................................",
    "................................",
    "................................",
};

static const char *const program_16[16] = {
    "................",
    "kkkkkkkkkkkkkkk.",
    "kbbbbbbbbbbbbbkd",
    "kBBBBBBBBBBBBBkd",
    "kkkkkkkkkkkkkkkd",
    "knnnnnnnnnnnnnkd",
    "knncnnnnnnnnnnkd",
    "knnncnnnnnnnnnkd",
    "knnnncnnnnnnnnkd",
    "knnncnnnnnnnnnkd",
    "knncnnnccccnnnkd",
    "knnnnnnnnnnnnnkd",
    "knnnnnnnnnnnnnkd",
    "kkkkkkkkkkkkkkkd",
    ".ddddddddddddddd",
    "................",
};

static const char *const archive_32[32] = {
    "................................",
    "................................",
    "................................",
    ".......kkkkkkkkkkkkkkkkkk.......",
    ".......kwwwwwwdggdwwwwwwk.......",
    "......k.aaaaaadggdaaaaaa.k......",
    "....aakaaaaaaadggdaaaaaaakaa....",
    "....akaaaaaaaadggdaaaaaaaaka....",
    "....akaaaaaaaadggdaaaaaaaaka....",
    "....kaaaaaaaaadggdaaaaaaaaak....",
    "...kkkkkkkkkkkdggdkkkkkkkkkkk...",
    "...kaaaaaaaaaadggdaaaaaaaaaak...",
    "...kaaaaaaaaaadggdaaaaaaaaaak...",
    "...kaaaaaaaaaadggdaaaaaaaaaak...",
    "...kaaaaaaaaaadggdaaaaaaaaaak...",
    "...kaaaaaaaaaadggdaaaaaaaaaak...",
    "...kaaaaaaaaaadggdaaaaaaaaaak...",
    "...kaazzzzzzaadggdaaaaaaaaaak...",
    "...kaazwwwwzaadggdaaaaaaaaaak...",
    "...kaazttttzaadggdaaaaaaaaaak...",
    "...kaaztttwzaadggdaaaaaaaaaak...",
    "...kaazwwwwzaadggdaaaaaaaaaak...",
    "...kaazzzzzzaadggdaaaaaaaaaak...",
    "...kaaaaaaaaaadggdaaaaaaaaaak...",
    "...kaaaaaaaaaadggdaaaaaaaaaak...",
    "...kaaaaaaaaaadggdaaaaaaaaaak...",
    "...kaaaaaaaaaadggdaaaaaaaaaak...",
    "...kzzzzzzzzzzddddzzzzzzzzzzk...",
    "...kkkkkkkkkkkkkkkkkkkkkkkkkk...",
    "................................",
    "................................",
    "................................",
};

static const char *const archive_16[16] = {
    "................",
    "...kkkkkkkkkk...",
    "..kwwwwggwwwwk..",
    "..kaaaaggaaaak..",
    ".kkkkkkggkkkkkk.",
    ".kaaaaaggaaaaak.",
    ".kaaaaaggaaaaak.",
    ".kaaaaaggaaaaak.",
    ".kawwwaggaaaaak.",
    ".kawwwaggaaaaak.",
    ".kawwwaggaaaaak.",
    ".kaaaaaggaaaaak.",
    ".kaaaaaggaaaaak.",
    ".kzzzzzggzzzzzk.",
    ".kkkkkkkkkkkkkk.",
    "................",
};

static const char *const trash_empty_32[32] = {
    "................................",
    "................................",
    "................................",
    ".............kkkkkk.............",
    ".............kllllk.............",
    ".............kggggk.............",
    "....kkkkkkkkkkkkkkkkkkkkkkkk....",
    "....kllllllllllllllllllllllk....",
    "....kggggggggggggggggggggggk....",
    "....kkkkkkkkkkkkkkkkkkkkkkkk....",
    "......klggdggggdggggdgggdk......",
    "......klggdggggdggggdgggdk......",
    "......klggdggggdggggdgggdk......",
    "......klggdggggdggggdgggdk......",
    "......klggdggggdggggdgggdk......",
    "......klggdggggdggggdgggdk......",
    "......klggdggggdggggdgggdk......",
    ".......klggdgggdgggdgggdk.......",
    ".......klggdgggdgggdgggdk.......",
    ".......klggdgggdgggdgggdk.......",
    ".......klggdgggdgggdgggdk.......",
    ".......klggdgggdgggdgggdk.......",
    ".......klggdgggdgggdgggdk.......",
    ".......klggdgggdgggdgggdk.......",
    "........klggdggdggdgggdk........",
    "........klggdggdggdgggdk........",
    "........klggdggdggdgggdk........",
    "........klggdggdggdgggdk........",
    "........klggdggdggdgggdk........",
    "........kkkkkkkkkkkkkkkk........",
    "................................",
    "................................",
};

static const char *const trash_empty_16[16] = {
    "................",
    "......kkkk......",
    "......kggk......",
    "..klllkkkklllk..",
    "..kkkkkkkkkkkk..",
    "...klgdggdggk...",
    "...klgdggdggk...",
    "...klgdggdggk...",
    "...klgdggdggk...",
    "...klgdggdggk...",
    "...klgdggdggk...",
    "....kldggdgk....",
    "....kldggdgk....",
    "....kldggdgk....",
    "....kldggdgk....",
    "....kkkkkkkk....",
};

static const char *const trash_full_32[32] = {
    "..............kkkkkkkkkkkkkkkkkk",
    "..............kllllllllllllllllk",
    "..............kggggggggggggggggk",
    "............kkkkkkkkkkkkkkkkkkkk",
    "............kyyyyyk.............",
    "......kkkkkkkoooookkkkkkkk......",
    "......kwwwwwkyyyyykwwwwwwk......",
    "......kwttttkyyyyykwttttwk......",
    "......kwtttwkyyyyykwtttwwk......",
    "......kwwwwwkyyyyykwwwwwwk......",
    ".....kkkkkkkkkkkkkkkkkkkkkk.....",
    "......klggdggggdggggdgggdk......",
    "......klggdggggdggggdgggdk......",
    "......klggdggggdggggdgggdk......",
    "......klggdggggdggggdgggdk......",
    "......klggdggggdggggdgggdk......",
    "......klggdggggdggggdgggdk......",
    ".......klggdgggdgggdgggdk.......",
    ".......klggdgggdgggdgggdk.......",
    ".......klggdgggdgggdgggdk.......",
    ".......klggdgggdgggdgggdk.......",
    ".......klggdgggdgggdgggdk.......",
    ".......klggdgggdgggdgggdk.......",
    ".......klggdgggdgggdgggdk.......",
    "........klggdggdggdgggdk........",
    "........klggdggdggdgggdk........",
    "........klggdggdggdgggdk........",
    "........klggdggdggdgggdk........",
    "........klggdggdggdgggdk........",
    "........kkkkkkkkkkkkkkkk........",
    "................................",
    "................................",
};

static const char *const trash_full_16[16] = {
    ".....klllllllllk",
    ".....kkkkkkkkkkk",
    ".......kkkkk....",
    "...kkkkkyyyk....",
    "...kwwwkyyyk....",
    "..kkkkkkkkkkkk..",
    "...klgdggdggk...",
    "...klgdggdggk...",
    "...klgdggdggk...",
    "...klgdggdggk...",
    "...klgdggdggk...",
    "....kldggdgk....",
    "....kldggdgk....",
    "....kldggdgk....",
    "....kldggdgk....",
    "....kkkkkkkk....",
};

static const char *const link_11[11] = {
    "kkkkkkkkkkk",
    "kwwwwwwwwwk",
    "kwwwwwwwkwk",
    "kwwwwkkkkkk",
    "kwwwkkkkkwk",
    "kwwkkwwwkwk",
    "kwwkkwwwwwk",
    "kwwkkwwwwwk",
    "kwwkkwwwwwk",
    "kwwwwwwwwwk",
    "kkkkkkkkkkk",
};

static const char *const link_7[7] = {
    "kkkkkkk",
    "kwwwwwk",
    "kwwkkwk",
    "kwwkkwk",
    "kwkwwwk",
    "kwwwwwk",
    "kkkkkkk",
};

typedef struct {
    const char *name;
    const char *const *big, *const *small;
} icon_def;

static const icon_def icons[UKD_ICON_COUNT] = {
    { "folder", folder_32, folder_16 },
    { "document", document_32, document_16 },
    { "text", text_32, text_16 },
    { "image", image_32, image_16 },
    { "program", program_32, program_16 },
    { "archive", archive_32, archive_16 },
    { "trash-empty", trash_empty_32, trash_empty_16 },
    { "trash-full", trash_full_32, trash_full_16 },
};

const char *ukd_icon_name(ukd_icon icon)
{
    return (unsigned)icon < UKD_ICON_COUNT ? icons[icon].name : NULL;
}

int ukd_icon_find(const char *name)
{
    for (int i = 0; name && i < UKD_ICON_COUNT; i++)
        if (!strcmp(icons[i].name, name))
            return i;
    return -1;
}

static bool colour(char c, uint32_t *rgb)
{
    for (size_t i = 0; i < sizeof palette / sizeof palette[0]; i++)
        if (palette[i].c == c) {
            *rgb = palette[i].rgb;
            return true;
        }
    return false;
}

/* Draw art (n rows of n characters) at (x0, y0). */
static void paint(const char *const *art, int n, int x0, int y0, int size,
                  uint32_t *px, uint8_t *mask)
{
    int stride = size / 8;
    for (int y = 0; y < n; y++)
        for (int x = 0; x < n; x++) {
            uint32_t rgb;
            if (!colour(art[y][x], &rgb))
                continue;
            int X = x0 + x, Y = y0 + y;
            px[Y * size + X] = rgb;
            mask[Y * stride + X / 8] |= (uint8_t)(0x80u >> (X % 8));
        }
}

bool ukd_icon_paint(ukd_icon icon, int size, bool link, uint32_t *px,
                    uint8_t *mask)
{
    if ((unsigned)icon >= UKD_ICON_COUNT || (size != 16 && size != 32) ||
        !px || !mask)
        return false;
    memset(px, 0, (size_t)size * (size_t)size * sizeof *px);
    memset(mask, 0, (size_t)size * (size_t)(size / 8));
    paint(size == 32 ? icons[icon].big : icons[icon].small, size, 0, 0,
          size, px, mask);
    if (link) {
        int b = size == 32 ? 11 : 7;
        paint(size == 32 ? link_11 : link_7, b, 0, size - b, size, px, mask);
    }
    return true;
}
