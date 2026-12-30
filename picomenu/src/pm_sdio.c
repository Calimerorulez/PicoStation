#include "pm_sdio.h"

#include <stdlib.h>
#include <string.h>

#include "ps1/cdrom.h"
#include "psxproject/cdrom.h"
#include "psxproject/delay.h"
#include "pm_crc32.h"
#include "pm_proto.h"

/* On-demand sector buffer (2352 B allocated on Enter, freed on Leave). */
static uint8_t *s_sdioSecBuf = NULL;
static uint16_t s_lastSeq = 0;

bool pmSdioBeginSession(void) {
    if (!s_sdioSecBuf) {
        s_sdioSecBuf = (uint8_t *)malloc(2352u);
    }
    return s_sdioSecBuf != NULL;
}

void pmSdioEndSession(void) {
    if (s_sdioSecBuf) {
        free(s_sdioSecBuf);
        s_sdioSecBuf = NULL;
    }
}

static bool sdioSendCmdFast(uint8_t command, uint16_t argument) {
    if (cdromShellOpenSeen) {
        return false;
    }
    for (int w = 0; w < 2000 && cdromBusy; w++) {
        if (cdromShellOpenSeen) {
            return false;
        }
        delayMicroseconds(50);
    }
    cdromBusy = false;
    uint8_t test[4] = {
        0x50,
        (uint8_t)(0xF0u | (command & 0x0Fu)),
        (uint8_t)((argument >> 8) & 0xFFu),
        (uint8_t)(argument & 0xFFu)
    };
    for (int attempt = 0; attempt < 3; attempt++) {
        if (cdromShellOpenSeen) {
            return false;
        }
        issueCDROMCommand(CDROM_CMD_TEST, test, sizeof(test));
        waitForINT3();
        if (waitingForInt5) {
            return true;
        }
        delayMicroseconds(3000);
    }
    return false;
}

static bool sdioReadVirtualSector(uint32_t lba, uint8_t *outPtr, uint32_t copyLen) {
    if (!s_sdioSecBuf) {
        return false;
    }
    memset(s_sdioSecBuf, 0, 64);
    startCDROMRead(lba, s_sdioSecBuf, 1, 2340, true, true);
    if (!waitingForInt5) {
        return false;
    }
    /* Match pm_sysinfo.c: Mode2 Form1 user payload begins at +12 in 2340-byte read. */
    memcpy(outPtr, s_sdioSecBuf + 12, copyLen);
    return true;
}

void pmSdioSyncSeq(void) {
    PmSdioStatus st;
    if (sdioReadVirtualSector(PICO_LBA_SDIO_STATUS, (uint8_t *)&st, sizeof(st)) &&
        memcmp(st.magic, "SDI1", 4) == 0) {
        s_lastSeq = st.seq;
    }
}

bool pmSdioSendBufRle(const uint8_t *data, uint32_t len) {
    if (!sdioSendCmdFast(PICO_CMD_IO_COMMAND, picoSdioArg(PICO_SDIO_OP_RESET_BUF, 0))) {
        return false;
    }

    uint32_t i = 0;
    while (i < len) {
        if (cdromShellOpenSeen) {
            return false;
        }
        uint8_t lo = data[i];
        uint8_t hi = (i + 1u < len) ? data[i + 1u] : 0u;
        uint16_t word = (uint16_t)lo | (uint16_t)((uint16_t)hi << 8);
        if (!sdioSendCmdFast(PICO_CMD_IO_DATA, word)) {
            return false;
        }
        i += 2u;

        /* Count consecutive identical LE16 words for RLE compression. */
        uint16_t run = 0;
        while (i + 1u < len && run < 1024u) {
            uint16_t nw = (uint16_t)data[i] | (uint16_t)((uint16_t)data[i + 1u] << 8);
            if (nw != word) break;
            run++;
            i += 2u;
        }
        if (run >= 2u) {
            if (!sdioSendCmdFast(PICO_CMD_IO_COMMAND, picoSdioArg(PICO_SDIO_OP_RLE_WORD, run))) {
                return false;
            }
        } else if (run == 1u) {
            if (!sdioSendCmdFast(PICO_CMD_IO_DATA, word)) {
                return false;
            }
        }
    }
    return true;
}

bool pmSdioPollStatus(uint16_t prevSeq, PmSdioStatus *out, int maxAttempts) {
    PmSdioStatus st;
    for (int attempt = 0; attempt < maxAttempts; attempt++) {
        if (cdromShellOpenSeen) {
            if (out) {
                memset(out, 0, sizeof(*out));
                out->state = PM_SDIO_ERR_NOSD;
            }
            return false;
        }
        memset(&st, 0, sizeof(st));
        if (sdioReadVirtualSector(PICO_LBA_SDIO_STATUS, (uint8_t *)&st, sizeof(st))) {
            if (memcmp(st.magic, "SDI1", 4) == 0 && st.seq != prevSeq) {
                s_lastSeq = st.seq;
                if (out) *out = st;
                return true;
            }
        }
        if (cdromShellOpenSeen) {
            if (out) {
                memset(out, 0, sizeof(*out));
                out->state = PM_SDIO_ERR_NOSD;
            }
            return false;
        }
        delayMicroseconds(8000);
    }
    if (out) {
        memset(out, 0, sizeof(*out));
        out->state = PM_SDIO_ERR_PROTO;
    }
    return false;
}

bool pmSdioReadData(uint8_t *out2048) {
    return sdioReadVirtualSector(PICO_LBA_SDIO_DATA, out2048, PM_SDIO_CHUNK_SIZE);
}

bool pmSdioOpenWrite(uint8_t dirKind, const char *filename, PmSdioStatus *out) {
    uint8_t nameBuf[60];
    memset(nameBuf, 0, sizeof(nameBuf));
    size_t n = strlen(filename);
    if (n > 56u) n = 56u;
    memcpy(nameBuf, filename, n);
    /* Include terminating NUL, rounded up to even length. */
    uint32_t sendLen = (uint32_t)((n + 2u) & ~1u);
    if (sendLen > sizeof(nameBuf)) sendLen = sizeof(nameBuf);

    uint16_t prevSeq = s_lastSeq;
    PmSdioStatus st;
    if (!pmSdioSendBufRle(nameBuf, sendLen) ||
        !sdioSendCmdFast(PICO_CMD_IO_COMMAND, picoSdioArg(PICO_SDIO_OP_OPEN_WRITE, dirKind ? 1u : 0u))) {
        if (out) {
            memset(out, 0, sizeof(*out));
            out->state = PM_SDIO_ERR_PROTO;
        }
        return false;
    }

    if (!pmSdioPollStatus(prevSeq, &st, 96)) {
        if (out) *out = st;
        return false;
    }
    if (out) *out = st;
    return st.state == PM_SDIO_OK;
}

bool pmSdioWriteChunkWithRetry(uint16_t chunkIdx, const uint8_t *data, uint32_t len, uint32_t *outLocalCrc, PmSdioStatus *out) {
    uint32_t localCrc = pmCrc32(data, len);
    if (outLocalCrc) *outLocalCrc = localCrc;

    PmSdioStatus st;
    memset(&st, 0, sizeof(st));
    st.state = PM_SDIO_ERR_PROTO;
    for (int retry = 0; retry < 3; retry++) {
        if (cdromShellOpenSeen) {
            st.state = PM_SDIO_ERR_NOSD;
            if (out) *out = st;
            return false;
        }
        uint16_t prevSeq = s_lastSeq;
        if (!pmSdioSendBufRle(data, len) ||
            !sdioSendCmdFast(PICO_CMD_IO_COMMAND, picoSdioArg(PICO_SDIO_OP_WRITE_CHUNK, chunkIdx))) {
            if (cdromShellOpenSeen) {
                st.state = PM_SDIO_ERR_NOSD;
                if (out) *out = st;
                return false;
            }
            st.state = PM_SDIO_ERR_PROTO;
            continue;
        }

        if (!pmSdioPollStatus(prevSeq, &st, 80)) {
            if (cdromShellOpenSeen) {
                st.state = PM_SDIO_ERR_NOSD;
                if (out) *out = st;
                return false;
            }
            continue;
        }
        if (st.state == PM_SDIO_OK && st.chunkCrc32 == localCrc) {
            if (out) *out = st;
            return true;
        }
        if (st.state == PM_SDIO_ERR_NOSD || st.state == PM_SDIO_ERR_OPEN || st.state == PM_SDIO_ERR_SIZE) {
            if (out) *out = st;
            return false;
        }
    }
    if (out) *out = st;
    return false;
}

bool pmSdioCloseWrite(bool abort, uint32_t expectedCrc, uint32_t expectedBytes, PmSdioStatus *out) {
    uint16_t prevSeq = s_lastSeq;
    PmSdioStatus st;
    if (!abort) {
        uint8_t meta[8];
        meta[0] = (uint8_t)(expectedCrc & 0xFFu);
        meta[1] = (uint8_t)((expectedCrc >> 8) & 0xFFu);
        meta[2] = (uint8_t)((expectedCrc >> 16) & 0xFFu);
        meta[3] = (uint8_t)((expectedCrc >> 24) & 0xFFu);
        meta[4] = (uint8_t)(expectedBytes & 0xFFu);
        meta[5] = (uint8_t)((expectedBytes >> 8) & 0xFFu);
        meta[6] = (uint8_t)((expectedBytes >> 16) & 0xFFu);
        meta[7] = (uint8_t)((expectedBytes >> 24) & 0xFFu);
        if (!pmSdioSendBufRle(meta, sizeof(meta))) {
            if (out) {
                memset(out, 0, sizeof(*out));
                out->state = PM_SDIO_ERR_PROTO;
            }
            return false;
        }
    }
    if (!sdioSendCmdFast(PICO_CMD_IO_COMMAND, picoSdioArg(PICO_SDIO_OP_CLOSE_COMMIT, abort ? 1u : 0u))) {
        if (out) {
            memset(out, 0, sizeof(*out));
            out->state = PM_SDIO_ERR_PROTO;
        }
        return false;
    }
    if (!pmSdioPollStatus(prevSeq, &st, abort ? 24 : 120)) {
        if (out) *out = st;
        return false;
    }
    if (out) *out = st;
    return st.state == PM_SDIO_OK;
}

bool pmSdioListSaves(char (*outNames)[PM_SDIO_NAME_STRIDE], uint16_t maxCount, uint16_t *outCount, PmSdioStatus *out) {
    if (outCount) *outCount = 0;
    uint16_t prevSeq = s_lastSeq;
    PmSdioStatus st;
    if (!sdioSendCmdFast(PICO_CMD_IO_COMMAND, picoSdioArg(PICO_SDIO_OP_LIST_SAVES, 0))) {
        if (out) {
            memset(out, 0, sizeof(*out));
            out->state = PM_SDIO_ERR_PROTO;
        }
        return false;
    }

    if (!pmSdioPollStatus(prevSeq, &st, 40)) {
        if (out) *out = st;
        return false;
    }
    if (out) *out = st;
    if (st.state != PM_SDIO_OK) {
        return false;
    }

    uint8_t raw[PM_SDIO_CHUNK_SIZE];
    if (!pmSdioReadData(raw) || memcmp(raw, "MCLS", 4) != 0) {
        if (out) out->state = PM_SDIO_ERR_READ;
        return false;
    }
    if (pmCrc32(raw, PM_SDIO_CHUNK_SIZE) != st.chunkCrc32) {
        if (out) out->state = PM_SDIO_ERR_READ;
        return false;
    }
    uint16_t count = (uint16_t)raw[4] | (uint16_t)((uint16_t)raw[5] << 8);
    if (count > PM_SDIO_MAX_SAVES) count = PM_SDIO_MAX_SAVES;
    if (count > maxCount) count = maxCount;
    for (uint16_t i = 0; i < count; i++) {
        memcpy(outNames[i], raw + 8u + (uint32_t)i * PM_SDIO_NAME_STRIDE, PM_SDIO_NAME_STRIDE);
        outNames[i][PM_SDIO_NAME_STRIDE - 1u] = '\0';
    }
    if (outCount) *outCount = count;
    return true;
}

bool pmSdioOpenRead(uint16_t idx, PmSdioStatus *out) {
    uint16_t prevSeq = s_lastSeq;
    PmSdioStatus st;
    if (!sdioSendCmdFast(PICO_CMD_IO_COMMAND, picoSdioArg(PICO_SDIO_OP_OPEN_READ, idx))) {
        if (out) {
            memset(out, 0, sizeof(*out));
            out->state = PM_SDIO_ERR_PROTO;
        }
        return false;
    }
    if (!pmSdioPollStatus(prevSeq, &st, 32)) {
        if (out) *out = st;
        return false;
    }
    if (out) *out = st;
    return st.state == PM_SDIO_OK;
}

bool pmSdioReadChunk(uint16_t chunkIdx, uint8_t *out2048, PmSdioStatus *out) {
    PmSdioStatus st;
    memset(&st, 0, sizeof(st));
    st.state = PM_SDIO_ERR_PROTO;
    for (int retry = 0; retry < 3; retry++) {
        if (cdromShellOpenSeen) {
            st.state = PM_SDIO_ERR_NOSD;
            if (out) *out = st;
            return false;
        }
        uint16_t prevSeq = s_lastSeq;
        if (!sdioSendCmdFast(PICO_CMD_IO_COMMAND, picoSdioArg(PICO_SDIO_OP_READ_CHUNK, chunkIdx))) {
            if (cdromShellOpenSeen) {
                st.state = PM_SDIO_ERR_NOSD;
                if (out) *out = st;
                return false;
            }
            st.state = PM_SDIO_ERR_PROTO;
            continue;
        }
        if (!pmSdioPollStatus(prevSeq, &st, 32)) {
            if (cdromShellOpenSeen) {
                st.state = PM_SDIO_ERR_NOSD;
                if (out) *out = st;
                return false;
            }
            continue;
        }
        if (st.state != PM_SDIO_OK) {
            if (out) *out = st;
            return false;
        }
        if (pmSdioReadData(out2048) && pmCrc32(out2048, PM_SDIO_CHUNK_SIZE) == st.chunkCrc32) {
            if (out) *out = st;
            return true;
        }
    }
    if (out) *out = st;
    return false;
}

void pmSdioCloseRead(void) {
    uint16_t prevSeq = s_lastSeq;
    if (!sdioSendCmdFast(PICO_CMD_IO_COMMAND, picoSdioArg(PICO_SDIO_OP_CLOSE_READ, 0))) {
        return;
    }
    PmSdioStatus st;
    pmSdioPollStatus(prevSeq, &st, 16);
}

bool pmSdioDeleteSave(const char *filename, PmSdioStatus *out) {
    if (!filename || filename[0] == '\0') {
        if (out) {
            memset(out, 0, sizeof(*out));
            out->state = PM_SDIO_ERR_NAME;
        }
        return false;
    }
    uint8_t nameBuf[60];
    memset(nameBuf, 0, sizeof(nameBuf));
    size_t n = strlen(filename);
    if (n > 56u) {
        if (out) {
            memset(out, 0, sizeof(*out));
            out->state = PM_SDIO_ERR_NAME;
        }
        return false;
    }
    memcpy(nameBuf, filename, n);
    uint32_t sendLen = (uint32_t)((n + 2u) & ~1u);
    if (sendLen > sizeof(nameBuf)) sendLen = sizeof(nameBuf);

    uint16_t prevSeq = s_lastSeq;
    PmSdioStatus st;
    if (!pmSdioSendBufRle(nameBuf, sendLen) ||
        !sdioSendCmdFast(PICO_CMD_IO_COMMAND, picoSdioArg(PICO_SDIO_OP_DELETE, 0))) {
        if (out) {
            memset(out, 0, sizeof(*out));
            out->state = PM_SDIO_ERR_PROTO;
        }
        return false;
    }
    if (!pmSdioPollStatus(prevSeq, &st, 64)) {
        if (out) *out = st;
        return false;
    }
    if (out) *out = st;
    return st.state == PM_SDIO_OK;
}
