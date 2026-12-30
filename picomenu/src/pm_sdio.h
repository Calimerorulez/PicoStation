#pragma once

#include <stdbool.h>
#include <stdint.h>

/* Bidirectional SDIO helpers (PS1 <-> RP2040 Core 1 FatFS).
 * Requires PicoStation Firmware 2.9+. */

#define PM_SDIO_CHUNK_SIZE   2048u
#define PM_SDIO_MAX_SAVES    32u
#define PM_SDIO_NAME_STRIDE  60u

typedef enum {
    PM_SDIO_IDLE      = 0,
    PM_SDIO_OK        = 1,
    PM_SDIO_ERR_NOSD  = 2,
    PM_SDIO_ERR_OPEN  = 3,
    PM_SDIO_ERR_WRITE = 4,
    PM_SDIO_ERR_SIZE  = 5,
    PM_SDIO_ERR_NAME  = 6,
    PM_SDIO_ERR_READ  = 7,
    PM_SDIO_ERR_PROTO = 8
} PmSdioState;

typedef struct __attribute__((packed)) {
    char     magic[4];   /* "SDI1" */
    uint16_t seq;
    uint8_t  state;
    uint8_t  op;
    uint32_t bytesDone;
    uint32_t chunkCrc32;
    uint32_t totalCrc32;
    uint32_t reserved[3];
} PmSdioStatus;

_Static_assert(sizeof(PmSdioStatus) == 32u, "PmSdioStatus must be 32 bytes");

/* Manage on-demand 2352-byte virtual sector buffer (0 B retained when closed). */
bool pmSdioBeginSession(void);
void pmSdioEndSession(void);

/* Reset client-side sequence tracking before starting a new operation. */
void pmSdioSyncSeq(void);

/* Low-level helpers. */
bool pmSdioSendBufRle(const uint8_t *data, uint32_t len);
bool pmSdioPollStatus(uint16_t prevSeq, PmSdioStatus *out, int maxAttempts);
bool pmSdioReadData(uint8_t *out2048);

/* High-level helpers returning true on confirmed SDIO OK status. */
bool pmSdioOpenWrite(uint8_t dirKind /*0=/Dumps/BIOS, 1=/Dumps/MemoryCards*/, const char *filename, PmSdioStatus *out);
bool pmSdioWriteChunkWithRetry(uint16_t chunkIdx, const uint8_t *data, uint32_t len, uint32_t *outLocalCrc, PmSdioStatus *out);
bool pmSdioCloseWrite(bool abort, uint32_t expectedCrc, uint32_t expectedBytes, PmSdioStatus *out);
bool pmSdioListSaves(char (*outNames)[PM_SDIO_NAME_STRIDE], uint16_t maxCount, uint16_t *outCount, PmSdioStatus *out);
bool pmSdioOpenRead(uint16_t idx, PmSdioStatus *out);
bool pmSdioReadChunk(uint16_t chunkIdx, uint8_t *out2048, PmSdioStatus *out);
void pmSdioCloseRead(void);
bool pmSdioDeleteSave(const char *filename, PmSdioStatus *out);
