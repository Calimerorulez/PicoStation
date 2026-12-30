#include "pm_ui.h"
#include "pm_font_sprites.h"
#include "pm_settings.h"
#include "ps1/gpucmd.h"
#include "ps1/registers.h"

#define FONT_FIRST_CHAR  0x21
#define FONT_SPACE_WIDTH 4
#define FONT_TAB_WIDTH   32
#define FONT_LINE_HEIGHT 13

void pmDrawSolidRect(DMAChain *chain, int x, int y, int w, int h, RgbColor color) {
    uint32_t *ptr = allocatePacket(chain, 3);
    ptr[0] = gp0_rgb(color.r, color.g, color.b) | gp0_rectangle(false, false, false);
    ptr[1] = gp0_xy(x, y);
    ptr[2] = gp0_xy(w, h);
}

void pmDrawBox(DMAChain *chain, int x, int y, int w, int h, bool bordered,
                RgbColor fill, bool semiTrans) {
    uint32_t *ptr = allocatePacket(chain, 3);
    ptr[0] = gp0_rgb(fill.r, fill.g, fill.b) | gp0_rectangle(false, semiTrans, false);
    ptr[1] = gp0_xy(x, y);
    ptr[2] = gp0_xy(w, h);

    if (bordered) {
        ptr = allocatePacket(chain, 7);
        ptr[0] = gp0_rgb(g_cfg.frame.r, g_cfg.frame.g, g_cfg.frame.b) | 0x48000000u; // Poly-line
        ptr[1] = gp0_xy(x - 1, y - 1);
        ptr[2] = gp0_xy(x + w, y - 1);
        ptr[3] = gp0_xy(x + w, y + h);
        ptr[4] = gp0_xy(x - 1, y + h);
        ptr[5] = gp0_xy(x - 1, y - 1);
        ptr[6] = 0x50005000u; // Poly-line terminator
    }
}

void pmDrawTexture(DMAChain *chain, const TextureInfo *tex, int x, int y) {
    uint32_t *ptr = allocatePacket(chain, 5);
    ptr[0] = gp0_texpage(tex->page, false, false);
    ptr[1] = gp0_rectangle(true, true, true);
    ptr[2] = gp0_xy(x, y);
    ptr[3] = gp0_uv(tex->u, tex->v, tex->clut);
    ptr[4] = gp0_xy(tex->width, tex->height);
}

void pmDrawTextureOpaque(DMAChain *chain, const TextureInfo *tex, int x, int y) {
    uint32_t *ptr = allocatePacket(chain, 5);
    ptr[0] = gp0_texpage(tex->page, false, false);
    ptr[1] = gp0_rectangle(true, true, false);
    ptr[2] = gp0_xy(x, y);
    ptr[3] = gp0_uv(tex->u, tex->v, tex->clut);
    ptr[4] = gp0_xy(tex->width, tex->height);
}

static const PmSpriteInfo *lookupGlyph(uint8_t ch) {
    if (ch < FONT_FIRST_CHAR || (ch > 0x98 && ch < 0xA0)) {
        ch = 0x7F;
    }
    // Exact PM sprite table layout (FUN_80011e18):
    //   0x21..0x98 -> indices   0..119 (120 entries, no gap slots for 0x99..0x9F)
    //   0xA0..0xFF -> indices 120..215 (96 Latin-1 entries)
    if (ch < 0xA0) {
        return &pmFontSprites[ch - FONT_FIRST_CHAR];
    }
    return &pmFontSprites[120 + (ch - 0xA0)];
}

/* The 8bpp font texture stores the directional arrows (0x88/0x89) with
 * yellow indices (0x21/0x1F) on transparent 0x04, unlike normal glyphs which
 * use white index 0x22 modulated by g_cfg.text. Patch the 24x8 VRAM region
 * (u=0..23, y=94..101) in place so arrows follow the active text color without
 * modifying the source pm_font_tex.dat asset. */
void pmPatchFontArrowGlyphs(const uint8_t *fontTex) {
    uint8_t buf[24 * 8] __attribute__((aligned(4)));
    for (int y = 0; y < 8; y++) {
        const uint8_t *src = fontTex + (94 + y) * 96;
        for (int x = 0; x < 24; x++) {
            uint8_t px = src[x];
            buf[y * 24 + x] = (px != 0x04) ? 0x22 : px;
        }
    }
    sendVRAMData(buf, 640, 94, 12, 8);
    waitForDMADone();
    GPU_GP0 = 0x01000000u; /* flush GPU texture cache after VRAM write */
}

int pmMeasureString(const char *str) {
    int width = 0;
    for (; *str; str++) {
        uint8_t ch = (uint8_t)*str;
        if (ch == ' ') {
            width += FONT_SPACE_WIDTH;
        } else if (ch == '\t') {
            width = (width + FONT_TAB_WIDTH) & ~(FONT_TAB_WIDTH - 1);
        } else if (ch == '\n' || ch == '\r') {
            break;
        } else {
            width += lookupGlyph(ch)->width;
        }
    }
    return width;
}

void pmPrintString(DMAChain *chain, const TextureInfo *font, int x, int y,
                    const char *str, int maxX) {
    int curX = x;
    int curY = y;

    uint32_t *ptr = allocatePacket(chain, 1);
    ptr[0] = gp0_texpage(font->page, false, false);

    for (; *str; str++) {
        uint8_t ch = (uint8_t)*str;
        if (ch == ' ') {
            curX += FONT_SPACE_WIDTH;
            continue;
        }
        if (ch == '\t') {
            curX = (curX + FONT_TAB_WIDTH) & ~(FONT_TAB_WIDTH - 1);
            continue;
        }
        if (ch == '\n') {
            curX = x;
            curY += FONT_LINE_HEIGHT;
            continue;
        }
        if (ch == '\r') {
            continue;
        }

        const PmSpriteInfo *sp = lookupGlyph(ch);
        // Directional arrows (0x80..0x89) use white index 0x22 in texture/VRAM so they
        // modulate with g_cfg.text across dark and light (PSone) themes.
        // PlayStation button/UI icon glyphs (0x8A..0x98) use untinted raw texture color.
        bool rawIcon = (ch >= 0x8A && ch <= 0x98);

        if (curX + sp->width <= maxX) {
            if (rawIcon) {
                ptr = allocatePacket(chain, 4);
                ptr[0] = gp0_rectangle(true, true, true);
                ptr[1] = gp0_xy(curX, curY);
                ptr[2] = gp0_uv(font->u + sp->x, font->v + sp->y, font->clut);
                ptr[3] = gp0_xy(sp->width, sp->height);
            } else {
                ptr = allocatePacket(chain, 4);
                ptr[0] = gp0_rgb(g_cfg.text.r, g_cfg.text.g, g_cfg.text.b) |
                         gp0_rectangle(true, false, false);
                ptr[1] = gp0_xy(curX, curY);
                ptr[2] = gp0_uv(font->u + sp->x, font->v + sp->y, font->clut);
                ptr[3] = gp0_xy(sp->width, sp->height);
            }
        }
        curX += sp->width;
    }
}

#define PM_SNOW_WIDTH  320
#define PM_SNOW_HEIGHT 240
#define PM_SNOW_COUNT  36

typedef struct {
    int32_t x;
    int32_t y;
    int32_t vy;
    uint8_t phase;
} PmSnowFlake;

static PmSnowFlake s_snow[PM_SNOW_COUNT];
static bool        s_snowInited = false;
static uint32_t    s_snowLastFrame = 0xFFFFFFFFu;
static uint32_t    s_snowRng = 0x19941203u;

static uint32_t snowRand(void) {
    uint32_t x = s_snowRng;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    s_snowRng = x;
    return x;
}

void pmDrawMenuSnow(DMAChain *chain, uint32_t frame) {
    static const int8_t kSway[16] = { -2, -2, -1, 0, 1, 2, 2, 2, 2, 2, 1, 0, -1, -2, -2, -2 };
    if (!s_snowInited) {
        for (int i = 0; i < PM_SNOW_COUNT; i++) {
            s_snow[i].x     = (int32_t)(snowRand() % (uint32_t)PM_SNOW_WIDTH) << 8;
            s_snow[i].y     = (int32_t)(snowRand() % (uint32_t)PM_SNOW_HEIGHT) << 8;
            s_snow[i].vy    = (i < 22)
                            ? (90 + (int32_t)(snowRand() % 70u))
                            : (185 + (int32_t)(snowRand() % 105u));
            s_snow[i].phase = (uint8_t)(snowRand() & 63u);
        }
        s_snowInited = true;
    }

    if (s_snowLastFrame != frame) {
        s_snowLastFrame = frame;
        for (int i = 0; i < PM_SNOW_COUNT; i++) {
            s_snow[i].y += s_snow[i].vy;
            if (s_snow[i].y >= (PM_SNOW_HEIGHT << 8)) {
                s_snow[i].y -= (PM_SNOW_HEIGHT << 8);
                s_snow[i].x  = (int32_t)(snowRand() % (uint32_t)PM_SNOW_WIDTH) << 8;
            }
            if ((frame & 7u) == ((uint32_t)i & 7u)) {
                s_snow[i].phase++;
                int32_t dx = (int32_t)kSway[(s_snow[i].phase >> 2) & 15u] << 6;
                s_snow[i].x += dx;
                if (s_snow[i].x < 0) s_snow[i].x += (PM_SNOW_WIDTH << 8);
                else if (s_snow[i].x >= (PM_SNOW_WIDTH << 8)) s_snow[i].x -= (PM_SNOW_WIDTH << 8);
            }
        }
    }

    const RgbColor colFar  = (g_cfg.theme == PM_THEME_PSONE_SLIM)
                           ? (RgbColor){0xEC, 0xF0, 0xFA}
                           : (RgbColor){0xC4, 0xD2, 0xEC};
    const RgbColor colNear = {0xFF, 0xFF, 0xFF};
    for (int i = 0; i < PM_SNOW_COUNT; i++) {
        int px = (int)(s_snow[i].x >> 8);
        int py = (int)(s_snow[i].y >> 8);
        if (i < 22) {
            pmDrawSolidRect(chain, px, py, 1, 1, colFar);
        } else {
            pmDrawSolidRect(chain, px, py, 2, 2, colNear);
        }
    }
}

/* ---- Seasonal New Year Fireworks (integer fixed-point 24.8, zero malloc/float) ---- */
#define PM_FW_MAX_ROCKETS 4
#define PM_FW_MAX_SPARKS  72

typedef struct {
    int32_t x, y;
    int32_t vx, vy;
    int16_t targetY;
    uint8_t colorIdx;
    uint8_t active;
} PmFwRocket;

typedef struct {
    int32_t x, y;
    int32_t vx, vy;
    uint8_t colorIdx;
    uint8_t life;
    uint8_t maxLife;
    uint8_t size;
} PmFwSpark;

static PmFwRocket s_fwRockets[PM_FW_MAX_ROCKETS];
static PmFwSpark  s_fwSparks[PM_FW_MAX_SPARKS];
static bool       s_fwInited = false;
static uint32_t   s_fwLastFrame = 0xFFFFFFFFu;
static uint8_t    s_fwCooldown = 0;
static uint8_t    s_fwRingIdx = 0;

/* 16 unit directions (22.5 deg steps) scaled by 256 */
static const int16_t kFwCos[16] = {
     256,  237,  181,   98,    0,  -98, -181, -237,
    -256, -237, -181,  -98,    0,   98,  181,  237
};
static const int16_t kFwSin[16] = {
       0,   98,  181,  237,  256,  237,  181,   98,
       0,  -98, -181, -237, -256, -237, -181,  -98
};

static const RgbColor kFwDarkPal[6] = {
    {0xFF, 0xD8, 0x48}, /* gold */
    {0x58, 0xE8, 0xFF}, /* cyan */
    {0xFF, 0x60, 0xC8}, /* magenta */
    {0xFF, 0xFA, 0xE0}, /* warm white */
    {0xFF, 0x90, 0x38}, /* soft orange */
    {0x68, 0xFF, 0x98}  /* mint green */
};

static const RgbColor kFwSlimPal[6] = {
    {0xD8, 0x88, 0x00}, /* amber gold */
    {0x00, 0x8C, 0xD0}, /* cerulean */
    {0xC8, 0x20, 0x88}, /* deep magenta */
    {0xFF, 0xFF, 0xF0}, /* bright ivory */
    {0xE0, 0x50, 0x10}, /* coral orange */
    {0x18, 0x9C, 0x50}  /* emerald */
};

static void pmDrawRectBlend(DMAChain *chain, int x, int y, int w, int h,
                            RgbColor color, bool semiTrans) {
    uint32_t *ptr = allocatePacket(chain, 3);
    ptr[0] = gp0_rgb(color.r, color.g, color.b) | gp0_rectangle(false, semiTrans, false);
    ptr[1] = gp0_xy(x, y);
    ptr[2] = gp0_xy(w, h);
}

static RgbColor fwFadeColor(RgbColor base, int scale256, bool slim) {
    if (scale256 < 0) scale256 = 0;
    if (scale256 > 256) scale256 = 256;
    if (slim) {
        /* Interpolate toward PSone grey background (0xB2, 0xB4, 0xAE) */
        const int inv = 256 - scale256;
        return (RgbColor){
            (uint8_t)(((int)base.r * scale256 + 0xB2 * inv) >> 8),
            (uint8_t)(((int)base.g * scale256 + 0xB4 * inv) >> 8),
            (uint8_t)(((int)base.b * scale256 + 0xAE * inv) >> 8)
        };
    }
    return (RgbColor){
        (uint8_t)(((int)base.r * scale256) >> 8),
        (uint8_t)(((int)base.g * scale256) >> 8),
        (uint8_t)(((int)base.b * scale256) >> 8)
    };
}

static void fwSpawnSpark(int32_t x, int32_t y, int32_t vx, int32_t vy,
                         uint8_t colorIdx, uint8_t maxLife, uint8_t size) {
    PmFwSpark *sp = &s_fwSparks[s_fwRingIdx];
    s_fwRingIdx = (uint8_t)((s_fwRingIdx + 1u) % (uint8_t)PM_FW_MAX_SPARKS);
    sp->x = x;
    sp->y = y;
    sp->vx = vx;
    sp->vy = vy;
    sp->colorIdx = (uint8_t)(colorIdx % 6u);
    sp->life = maxLife;
    sp->maxLife = maxLife;
    sp->size = size;
}

static void fwExplode(int32_t x, int32_t y, uint8_t colorIdx) {
    uint8_t pattern = (uint8_t)(snowRand() & 1u);
    if (pattern == 0u) {
        /* Chrysanthemum: 16 radial sparks with gentle speed variation */
        for (int i = 0; i < 16; i++) {
            int32_t spd = 230 + (int32_t)(snowRand() % 131u); /* 230..360 */
            int32_t vx = ((int32_t)kFwCos[i] * spd) >> 8;
            int32_t vy = ((int32_t)kFwSin[i] * spd) >> 8;
            uint8_t maxLife = (uint8_t)(44u + (snowRand() % 21u)); /* 44..64 */
            uint8_t c = ((i & 3) == 0 && (snowRand() & 1u)) ? 3u : colorIdx;
            fwSpawnSpark(x, y, vx, vy, c, maxLife, 2u);
        }
    } else {
        /* Double ring: 12 outer + 6 inner complementary/gold */
        uint8_t innerColor = (colorIdx == 0u) ? 3u : 0u;
        for (int i = 0; i < 12; i++) {
            int dir = (i * 16) / 12;
            int32_t spd = 316 + (int32_t)(snowRand() % 49u); /* 316..364 */
            int32_t vx = ((int32_t)kFwCos[dir] * spd) >> 8;
            int32_t vy = ((int32_t)kFwSin[dir] * spd) >> 8;
            uint8_t maxLife = (uint8_t)(48u + (snowRand() % 17u)); /* 48..64 */
            fwSpawnSpark(x, y, vx, vy, colorIdx, maxLife, 2u);
        }
        for (int i = 0; i < 6; i++) {
            int dir = ((i * 16) / 6 + 1) & 15;
            int32_t spd = 155 + (int32_t)(snowRand() % 41u); /* 155..195 */
            int32_t vx = ((int32_t)kFwCos[dir] * spd) >> 8;
            int32_t vy = ((int32_t)kFwSin[dir] * spd) >> 8;
            uint8_t maxLife = (uint8_t)(40u + (snowRand() % 16u)); /* 40..55 */
            fwSpawnSpark(x, y, vx, vy, innerColor, maxLife, 2u);
        }
    }
}

static void fwLaunchRocket(int idx) {
    PmFwRocket *rk = &s_fwRockets[idx];
    if ((snowRand() & 1u) == 0u) {
        /* Upper-right open sky zone (above cover box in Style 0, top-right in Style 1) */
        rk->x = (int32_t)(188u + (snowRand() % 109u)) << 8; /* 188..296 */
        rk->targetY = (int16_t)(16u + (snowRand() % 47u));  /* 16..62 */
    } else {
        /* Upper-left / top-center zone (visible near top border and behind logo) */
        rk->x = (int32_t)(20u + (snowRand() % 167u)) << 8;  /* 20..186 */
        rk->targetY = (int16_t)(14u + (snowRand() % 31u));  /* 14..44 */
    }
    rk->y = (int32_t)238 << 8;
    rk->vx = (int32_t)(snowRand() % 89u) - 44;              /* -44..+44 */
    rk->vy = -960 - (int32_t)(snowRand() % 181u);           /* -960..-1140 */
    rk->colorIdx = (uint8_t)(snowRand() % 6u);
    rk->active = 1u;
}

void pmDrawMenuFireworks(DMAChain *chain, uint32_t frame) {
    if (!s_fwInited) {
        for (int i = 0; i < PM_FW_MAX_ROCKETS; i++) s_fwRockets[i].active = 0u;
        for (int i = 0; i < PM_FW_MAX_SPARKS; i++) s_fwSparks[i].life = 0u;
        /* Pre-stage 2 ascending rockets and 1 active high burst for immediate feedback */
        s_fwRockets[0].x = (int32_t)68 << 8;
        s_fwRockets[0].y = (int32_t)150 << 8;
        s_fwRockets[0].vx = 20;
        s_fwRockets[0].vy = -960;
        s_fwRockets[0].targetY = 24;
        s_fwRockets[0].colorIdx = 1u;
        s_fwRockets[0].active = 1u;

        s_fwRockets[1].x = (int32_t)248 << 8;
        s_fwRockets[1].y = (int32_t)172 << 8;
        s_fwRockets[1].vx = -16;
        s_fwRockets[1].vy = -1020;
        s_fwRockets[1].targetY = 36;
        s_fwRockets[1].colorIdx = 2u;
        s_fwRockets[1].active = 1u;

        fwExplode((int32_t)242 << 8, (int32_t)40 << 8, 0u);
        s_fwCooldown = 26u;
        s_fwInited = true;
    }

    if (s_fwLastFrame != frame) {
        s_fwLastFrame = frame;

        /* Spawn rockets periodically */
        if (s_fwCooldown > 0u) {
            s_fwCooldown--;
        } else {
            for (int i = 0; i < PM_FW_MAX_ROCKETS; i++) {
                if (!s_fwRockets[i].active) {
                    fwLaunchRocket(i);
                    s_fwCooldown = (uint8_t)(28u + (snowRand() % 38u)); /* 28..65 frames */
                    break;
                }
            }
        }

        /* Step rockets */
        for (int i = 0; i < PM_FW_MAX_ROCKETS; i++) {
            PmFwRocket *rk = &s_fwRockets[i];
            if (!rk->active) continue;
            rk->x += rk->vx;
            rk->y += rk->vy;
            rk->vy += 7;
            if ((rk->y >> 8) <= (int32_t)rk->targetY || rk->vy >= -100) {
                fwExplode(rk->x, rk->y, rk->colorIdx);
                rk->active = 0u;
            }
        }

        /* Step sparks */
        for (int i = 0; i < PM_FW_MAX_SPARKS; i++) {
            PmFwSpark *sp = &s_fwSparks[i];
            if (sp->life == 0u) continue;
            sp->x += sp->vx;
            sp->y += sp->vy;
            sp->vx -= (sp->vx >> 5);
            sp->vy -= (sp->vy >> 5);
            sp->vy += 12; /* gravity */
            sp->life--;
        }
    }

    /* Guarantee deterministic ABR=0 (50% semitransparency) on real PS1 GPU */
    {
        uint32_t *tp = allocatePacket(chain, 1);
        tp[0] = gp0_texpage(gp0_page(0, 0, GP0_BLEND_SEMITRANS, GP0_COLOR_16BPP), true, false);
    }

    const bool slim = (g_cfg.theme == PM_THEME_PSONE_SLIM);
    const RgbColor *pal = slim ? kFwSlimPal : kFwDarkPal;

    /* Draw rockets + short trails */
    for (int i = 0; i < PM_FW_MAX_ROCKETS; i++) {
        const PmFwRocket *rk = &s_fwRockets[i];
        if (!rk->active) continue;
        RgbColor base = pal[rk->colorIdx];
        RgbColor head = slim ? base : (RgbColor){0xFF, 0xFA, 0xE0};
        RgbColor tr1  = fwFadeColor(base, 180, slim);
        RgbColor tr2  = fwFadeColor(base, 100, slim);

        int hx = (int)(rk->x >> 8), hy = (int)(rk->y >> 8);
        if (hx >= 0 && hx < PM_SNOW_WIDTH && hy >= 0 && hy < PM_SNOW_HEIGHT) {
            pmDrawRectBlend(chain, hx, hy, 2, 2, head, false);
        }
        int t1x = (int)((rk->x - rk->vx * 2) >> 8), t1y = (int)((rk->y - rk->vy * 2) >> 8);
        if (t1x >= 0 && t1x < PM_SNOW_WIDTH && t1y >= 0 && t1y < PM_SNOW_HEIGHT) {
            pmDrawRectBlend(chain, t1x, t1y, 1, 1, tr1, false);
        }
        int t2x = (int)((rk->x - rk->vx * 4) >> 8), t2y = (int)((rk->y - rk->vy * 4) >> 8);
        if (t2x >= 0 && t2x < PM_SNOW_WIDTH && t2y >= 0 && t2y < PM_SNOW_HEIGHT) {
            pmDrawRectBlend(chain, t2x, t2y, 1, 1, tr2, true);
        }
    }

    /* Draw sparks with fade, subtle twinkle and tail */
    for (int i = 0; i < PM_FW_MAX_SPARKS; i++) {
        const PmFwSpark *sp = &s_fwSparks[i];
        if (sp->life == 0u || sp->maxLife == 0u) continue;

        int life = (int)sp->life;
        int maxL = (int)sp->maxLife;
        int px = (int)(sp->x >> 8);
        int py = (int)(sp->y >> 8);
        if (px < 0 || px >= PM_SNOW_WIDTH || py < 0 || py >= PM_SNOW_HEIGHT) continue;

        /* Dark themes fade 255 -> 48; PSone fades cleanly toward background */
        int scale = slim
                  ? (255 * life) / maxL
                  : 48 + (207 * life) / maxL;
        if (((life + i) & 3) == 0) {
            scale = (scale * 3) >> 2;
        }
        RgbColor col = fwFadeColor(pal[sp->colorIdx], scale, slim);
        bool big = (life > (maxL * 2) / 5);
        bool semi = slim ? (life <= maxL / 2) : (life <= maxL / 3);

        if (big) {
            pmDrawRectBlend(chain, px, py, 2, 2, col, semi);
            int tx = (int)((sp->x - sp->vx * 2) >> 8);
            int ty = (int)((sp->y - sp->vy * 2) >> 8);
            if (tx >= 0 && tx < PM_SNOW_WIDTH && ty >= 0 && ty < PM_SNOW_HEIGHT) {
                RgbColor tail = fwFadeColor(pal[sp->colorIdx], scale >> 1, slim);
                pmDrawRectBlend(chain, tx, ty, 1, 1, tail, true);
            }
        } else {
            pmDrawRectBlend(chain, px, py, 1, 1, col, semi);
        }
    }
}

void pmDrawSeasonalBg(DMAChain *chain, uint32_t frame) {
    switch (g_cfg.snow) {
        case PM_SEASON_CHRISTMAS:
            pmDrawMenuSnow(chain, frame);
            break;
        case PM_SEASON_NEWYEAR:
            pmDrawMenuFireworks(chain, frame);
            break;
        default:
            break;
    }
}
