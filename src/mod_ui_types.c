#include "global.h"
#if WASM
#include "mod/mod_ui_types.h"
#include "sprite.h"
#include "decompress.h"
#include "graphics.h"
#include "pokemon.h"
#include "constants/pokemon.h"

#define TYPE_ICON_COUNT (NUMBER_OF_MON_TYPES + 5) // + contest categories in the sheet
#define TYPE_ICON_TILE_BYTES 0x100               // 32x16 4bpp = 8 tiles
#define TAG_TYPE_GFX_BASE 0xD7C0                 // + type
#define TAG_TYPE_PAL_BASE 0xD7F0                 // + palette index (0..2)

static u8 sGfx[TYPE_ICON_COUNT * TYPE_ICON_TILE_BYTES];
static u16 sPal[3 * 16];
static bool8 sDecompressed;
static struct SpriteTemplate sTemplates[TYPE_ICON_COUNT];

// Which of the three icon palettes each type uses (mirrors the summary screen).
static const u8 sTypePalette[TYPE_ICON_COUNT] =
{
    [TYPE_NORMAL] = 0, [TYPE_FIGHTING] = 0, [TYPE_FLYING] = 1, [TYPE_POISON] = 1, [TYPE_GROUND] = 0,
    [TYPE_ROCK] = 0, [TYPE_BUG] = 2, [TYPE_GHOST] = 1, [TYPE_STEEL] = 0, [TYPE_MYSTERY] = 2,
    [TYPE_FIRE] = 0, [TYPE_WATER] = 1, [TYPE_GRASS] = 2, [TYPE_ELECTRIC] = 0, [TYPE_PSYCHIC] = 1,
    [TYPE_ICE] = 1, [TYPE_DRAGON] = 2, [TYPE_DARK] = 0,
    [NUMBER_OF_MON_TYPES + 0] = 0, [NUMBER_OF_MON_TYPES + 1] = 1, [NUMBER_OF_MON_TYPES + 2] = 1,
    [NUMBER_OF_MON_TYPES + 3] = 2, [NUMBER_OF_MON_TYPES + 4] = 0,
};

static const struct OamData sOam =
{
    .y = 0,
    .affineMode = ST_OAM_AFFINE_OFF,
    .objMode = ST_OAM_OBJ_NORMAL,
    .mosaic = FALSE,
    .bpp = ST_OAM_4BPP,
    .shape = SPRITE_SHAPE(32x16),
    .x = 0,
    .matrixNum = 0,
    .size = SPRITE_SIZE(32x16),
    .tileNum = 0,
    .priority = 1,
    .paletteNum = 0,
    .affineParam = 0,
};

static const union AnimCmd sAnim[] = { ANIMCMD_FRAME(0, 0), ANIMCMD_END };
static const union AnimCmd *const sAnims[] = { sAnim };

static void Decompress(void)
{
    if (sDecompressed)
        return;
    LZDecompressWram(gMoveTypes_Gfx, sGfx);
    LZDecompressWram(gMoveTypes_Pal, sPal);
    sDecompressed = TRUE;
}

void ModTypeIcons_Reset(void)
{
    // Tiles and palettes live in the sprite allocator; a scene that calls
    // ResetSpriteData()/FreeAllSpritePalettes() drops them, and we re-check the
    // tags before every create, so nothing else to do here.
}

static bool8 EnsureLoaded(u8 type)
{
    struct SpriteSheet sheet;
    struct SpritePalette palette;
    u8 pal = sTypePalette[type];

    Decompress();
    if (GetSpriteTileStartByTag(TAG_TYPE_GFX_BASE + type) == 0xFFFF)
    {
        sheet.data = sGfx + type * TYPE_ICON_TILE_BYTES;
        sheet.size = TYPE_ICON_TILE_BYTES;
        sheet.tag = TAG_TYPE_GFX_BASE + type;
        if (LoadSpriteSheet(&sheet) == 0)
            return FALSE;
    }
    if (IndexOfSpritePaletteTag(TAG_TYPE_PAL_BASE + pal) == 0xFF)
    {
        palette.data = sPal + pal * 16;
        palette.tag = TAG_TYPE_PAL_BASE + pal;
        if (LoadSpritePalette(&palette) == 0xFF)
            return FALSE;
    }
    return TRUE;
}

u8 ModTypeIcon_Create(u8 type, s16 x, s16 y, u8 subpriority, u8 oamPriority)
{
    u8 spriteId;

    if (type >= TYPE_ICON_COUNT)
        return SPRITE_NONE;
    if (!EnsureLoaded(type))
        return SPRITE_NONE;

    sTemplates[type].tileTag = TAG_TYPE_GFX_BASE + type;
    sTemplates[type].paletteTag = TAG_TYPE_PAL_BASE + sTypePalette[type];
    sTemplates[type].oam = &sOam;
    sTemplates[type].anims = sAnims;
    sTemplates[type].images = NULL;
    sTemplates[type].affineAnims = gDummySpriteAffineAnimTable;
    sTemplates[type].callback = SpriteCallbackDummy;

    spriteId = CreateSprite(&sTemplates[type], x, y, subpriority);
    if (spriteId != MAX_SPRITES)
        gSprites[spriteId].oam.priority = oamPriority;
    return spriteId == MAX_SPRITES ? SPRITE_NONE : spriteId;
}

void ModTypeIcon_Destroy(u8 *spriteId)
{
    if (*spriteId != SPRITE_NONE && *spriteId < MAX_SPRITES)
    {
        if (gSprites[*spriteId].inUse)
            DestroySprite(&gSprites[*spriteId]);
        *spriteId = SPRITE_NONE;
    }
}

#endif // WASM
