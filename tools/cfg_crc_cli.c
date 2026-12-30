/* host CLI: cfg_crc_cli FILE -> prints CRC32 + CRCVALID + keys.
 * cfg_crc_cli --emit FILE -> write canonical ini.
 * cfg_crc_cli --promote FILE_IN FILE_OUT -> mirror pmSettingsApplyReleaseSeasonDefault(). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include "pm_cfg_crc.h"

#define SEASON_RELEASE_TAG     "2.9"
#define SEASON_RELEASE_DEFAULT 2u

static uint8_t *readfile(const char *p, long *n) {
    FILE *f = fopen(p, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long s = ftell(f);
    if (s < 0) { fclose(f); return NULL; }
    fseek(f, 0, SEEK_SET);
    uint8_t *b = (uint8_t *)malloc((size_t)s + 1u);
    if (!b) { fclose(f); return NULL; }
    size_t got = fread(b, 1, (size_t)s, f);
    b[got] = 0;
    fclose(f);
    *n = (long)got;
    return b;
}

static bool parseKeyStr(const char *text, const char *key, char *outBuf, size_t outSize) {
    size_t klen = strlen(key);
    const char *p = text;
    if (!outBuf || outSize < 2u) return false;
    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
        if (!*p) break;
        const char *lineEnd = p;
        while (*lineEnd && *lineEnd != '\n' && *lineEnd != '\r') lineEnd++;
        if (strncmp(p, key, klen) == 0) {
            const char *v = p + klen;
            while (v < lineEnd && (*v == ' ' || *v == '\t')) v++;
            if (v < lineEnd && *v == '=') {
                v++;
                while (v < lineEnd && (*v == ' ' || *v == '\t')) v++;
                const char *end = v;
                while (end < lineEnd && *end != '#' && *end != ';') end++;
                while (end > v && (end[-1] == ' ' || end[-1] == '\t')) end--;
                size_t len = (size_t)(end - v);
                if (len == 0u) return false;
                if (len >= outSize) len = outSize - 1u;
                memcpy(outBuf, v, len);
                outBuf[len] = '\0';
                return true;
            }
        }
        p = lineEnd;
    }
    return false;
}

static bool lineStartsKey(const char *p, const char *key) {
    size_t klen = strlen(key);
    if (strncmp(p, key, klen) != 0) return false;
    const char *q = p + klen;
    while (*q == ' ' || *q == '\t') q++;
    return *q == '=';
}

static uint32_t findCanonicalBodyLen(const char *text, uint32_t len) {
    uint32_t pos = 0u;
    while (pos < len) {
        if (lineStartsKey(text + pos, "rev") ||
            lineStartsKey(text + pos, "crc32") ||
            lineStartsKey(text + pos, "snow") ||
            lineStartsKey(text + pos, "latest")) {
            return pos;
        }
        while (pos < len && text[pos] != '\n') pos++;
        if (pos < len && text[pos] == '\n') pos++;
    }
    return len;
}

int main(int argc, char **argv) {
    if (argc >= 3 && strcmp(argv[1], "--emit") == 0) {
        const char *body =
            "background=080828\nframe=3141C5\nfilelist=222662\ncursor=4C5EF0\ntext=FFFFFF\n"
            "style=0\nwallpaper=0\nactopen=14\nactback=13\nlang=8\nscreensaver=60\n"
            "theme=0\nopt_overclock=1\nopt_edc=1\nopt_bootsector=1\nsave_target=1\nautostart=0\nppskin=0\n";
        uint32_t crc = pmCrc32((const uint8_t *)body, (uint32_t)strlen(body));
        FILE *f = fopen(argv[2], "wb");
        if (!f) { fprintf(stderr, "open out fail\n"); return 2; }
        fprintf(f, "%srev=7\ncrc32=0x%08X\nsnow=2\nlatest=%s\n", body, crc, SEASON_RELEASE_TAG);
        fclose(f);
        return 0;
    }
    if (argc >= 4 && strcmp(argv[1], "--promote") == 0) {
        long n = 0;
        uint8_t *b = readfile(argv[2], &n);
        if (!b) { fprintf(stderr, "no file\n"); return 2; }
        const char *txt = (const char *)b;
        if (strstr(txt, "crc32=") != NULL && !pmValidateCfgCrc(b, (uint32_t)n)) {
            free(b);
            fprintf(stderr, "bad crc\n");
            return 3;
        }
        uint32_t bodyLen = findCanonicalBodyLen(txt, (uint32_t)n);
        char latest[16];
        latest[0] = '\0';
        parseKeyStr(txt, "latest", latest, sizeof(latest));
        unsigned long rev = 0ul;
        {
            char tmp[32];
            if (parseKeyStr(txt, "rev", tmp, sizeof(tmp))) rev = strtoul(tmp, NULL, 10);
        }
        unsigned long snow = 1ul;
        {
            char tmp[32];
            if (parseKeyStr(txt, "snow", tmp, sizeof(tmp))) snow = strtoul(tmp, NULL, 10);
        }
        if (snow > 2ul) snow = 2ul;

        int promoted = 0;
        if (strcmp(latest, SEASON_RELEASE_TAG) != 0) {
            snow = SEASON_RELEASE_DEFAULT;
            strncpy(latest, SEASON_RELEASE_TAG, sizeof(latest) - 1u);
            latest[sizeof(latest) - 1u] = '\0';
            rev += 1ul;
            promoted = 1;
        }

        FILE *f = fopen(argv[3], "wb");
        if (!f) { free(b); fprintf(stderr, "open out fail\n"); return 2; }
        if (bodyLen > 0u) fwrite(txt, 1, bodyLen, f);
        if (bodyLen > 0u && txt[bodyLen - 1u] != '\n') fputc('\n', f);
        uint32_t crc = pmCrc32(b, bodyLen);
        fprintf(f, "rev=%lu\ncrc32=0x%08X\nsnow=%lu\nlatest=%s\n", rev, crc, snow, latest);
        fclose(f);
        free(b);

        long outN = 0;
        uint8_t *outB = readfile(argv[3], &outN);
        int outValid = (outB && pmValidateCfgCrc(outB, (uint32_t)outN)) ? 1 : 0;
        free(outB);
        printf("PROMOTED=%d\n", promoted);
        printf("CRCVALID=%d\n", outValid);
        printf("rev=%lu\n", rev);
        printf("snow=%lu\n", snow);
        printf("latest=%s\n", latest);
        return outValid ? 0 : 4;
    }
    if (argc < 2) { fprintf(stderr, "usage\n"); return 2; }
    long n = 0;
    uint8_t *b = readfile(argv[1], &n);
    if (!b) { fprintf(stderr, "no file\n"); return 2; }
    printf("CRC32=0x%08X\n", pmCrc32(b, (uint32_t)n));
    printf("CRCVALID=%d\n", pmValidateCfgCrc(b, (uint32_t)n) ? 1 : 0);
    { const char *q = strstr((const char *)b, "rev="); printf("rev=%lu\n", q ? strtoul(q + 4, NULL, 10) : 0ul); }
    { const char *q = strstr((const char *)b, "theme="); printf("theme=%lu\n", q ? strtoul(q + 6, NULL, 10) : 999ul); }
    { const char *q = strstr((const char *)b, "save_target="); printf("save_target=%lu\n", q ? strtoul(q + 12, NULL, 10) : 999ul); }
    { const char *q = strstr((const char *)b, "snow="); printf("snow=%lu\n", q ? strtoul(q + 5, NULL, 10) : 999ul); }
    {
        char latest[16];
        latest[0] = '\0';
        parseKeyStr((const char *)b, "latest", latest, sizeof(latest));
        printf("latest=%s\n", latest);
    }
    printf("crc32_key=0x%08lX\n", 0ul);
    free(b);
    return 0;
}
