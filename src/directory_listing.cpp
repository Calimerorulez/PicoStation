#define _GNU_SOURCE
#include "directory_listing.h"
#include "pm_cfg_crc.h"

#include <stddef.h>
#include <stdint.h>
#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "global.h"
#include "ff.h"
#include "diskio.h"
#include "hardware/adc.h"
#include "hardware/clocks.h"
#include "pico/stdlib.h"
#include "listingBuilder.h"
#include "logging.h"
#include "picostation.h"
#include "status_led.h"

#if DEBUG_FILEIO
#define DEBUG_PRINT(...) printf(__VA_ARGS__)
#else
#define DEBUG_PRINT(...) while (0)
#endif

namespace picostation
{

namespace
{
    char currentDirectory[c_maxFilePathLength + 1];
    listingBuilder* fileListing;
}  // namespace

static FIL cover_fp;
static FIL cheat_fp;
static FIL cfg_fp;
static FIL bg_fp;
static FATFS s_fatFS;
static bool sd_present = false;
static bool s_dirCountValid = false;
static uint16_t s_cachedDirCount = 0;
static uint16_t s_transferBuf[1162];
static const uint32_t kRetryMs[4] = { 50, 80, 100, 120 };

// Audit finding: ping-pong part cache for menu assets. open*() preloads
// parts cur+cur+1; read*() serves from cache and prefetches cur+2 while the
// PS1 consumes the current sector over DMA (no SD read in the delivery path
// for the common sequential case). Fallback: resync load in assetEnsure().
enum class AssetKind : uint8_t { NONE = 0, COVER, CHEAT, BG, CFG };

struct SdioWorkArea
{
    FIL     fp;
    DIR     dir;
    FILINFO fi;
    char    tmpPath[104];
    char    dstPath[100];
    char    bakPath[104];
    char    nameBuf[64];
};

union alignas(alignof(SdioWorkArea)) SharedAssetSdioArena
{
    struct
    {
        uint8_t slot[2][2316];
    } asset;
    struct
    {
        SdioWorkArea work;
        uint8_t _pad[2316u - sizeof(SdioWorkArea)];
        volatile uint8_t buf[2048];
    } sdio;
};
static_assert(sizeof(SdioWorkArea) <= 2316u, "SdioWorkArea exceeds asset slot 0");
static_assert(alignof(SharedAssetSdioArena) >= 4u, "Arena must be at least 4-byte aligned");
static_assert(alignof(SharedAssetSdioArena) >= alignof(SdioWorkArea), "Arena alignment for SdioWorkArea");
static_assert(offsetof(SharedAssetSdioArena, sdio.work) == 0u, "sdio.work must be at offset 0");
static_assert(offsetof(SharedAssetSdioArena, sdio.buf) == 2316u, "sdio.buf must alias asset slot 1");
static_assert((offsetof(SharedAssetSdioArena, sdio.buf) % 4u) == 0u, "sdio.buf must be 4-byte aligned");
static_assert(sizeof(SharedAssetSdioArena) == sizeof(uint8_t[2][2316]), "Arena must not exceed s_assetSlot");

static SharedAssetSdioArena s_sharedArena;
volatile uint8_t (&g_sdioBuf)[2048] = s_sharedArena.sdio.buf;

static AssetKind s_assetKind = AssetKind::NONE;
static uint32_t  s_assetBytes[2] = {0, 0};
static bool      s_assetValid[2] = {false, false};
static uint32_t  s_assetCur = 0;
static bool      s_sdioWriteOpen = false;
static bool      s_sdioReadOpen = false;

static void invalidateAssetCache()
{
    s_assetKind = AssetKind::NONE;
    s_assetValid[0] = false;
    s_assetValid[1] = false;
    s_assetBytes[0] = 0;
    s_assetBytes[1] = 0;
    s_assetCur = 0;
}

static bool isSdioArenaLocked()
{
    const uint32_t irq = picostation::lockFileCmd();
    const bool locked = (picostation::g_sdioBusy || picostation::g_sdioAcceptData || s_sdioWriteOpen || s_sdioReadOpen);
    picostation::unlockFileCmd(irq);
    return locked;
}

static bool consumeAssetCacheDirty()
{
    const uint32_t irq = picostation::lockFileCmd();
    const bool dirty = picostation::g_assetCacheDirty;
    if (dirty)
    {
        picostation::g_assetCacheDirty = false;
    }
    picostation::unlockFileCmd(irq);
    return dirty;
}
static char     s_lastGameCache[160];
static bool     s_adcTempInit = false;
static bool     s_sdUsageCached = false;
static uint32_t s_cachedSdTotalMB = 0;
static uint32_t s_cachedSdUsedMB  = 0xFFFFFFFFu;
static volatile bool s_sdNeedsRemount = false;

static bool matchesListingFilter(const FILINFO &entry)
{
    if (entry.fattrib & AM_HID)
    {
        return false;
    }
    if (entry.fattrib & AM_DIR)
    {
        // Hide internal system/player folders from the root PicoMenu listing
        if (currentDirectory[0] == '\0' &&
            (strcasecmp(entry.fname, "UPDATE") == 0 ||
             strcasecmp(entry.fname, "PICOPLAYER") == 0 ||
             strcasecmp(entry.fname, "Dumps") == 0))
        {
            return false;
        }
        return true;
    }
    const size_t len = strlen(entry.fname);
    return len >= 4u && strcasecmp(entry.fname + len - 4u, ".cue") == 0;
}

void DirectoryListing::init()
{
    sd_present = false;
    s_sdUsageCached   = false;
    s_cachedSdTotalMB = 0;
    s_cachedSdUsedMB  = 0xFFFFFFFFu;
    
    memset(&cover_fp, 0, sizeof(FIL));
    memset(&cheat_fp, 0, sizeof(FIL));
    memset(&cfg_fp, 0, sizeof(FIL));
    memset(&bg_fp, 0, sizeof(FIL));
    memset(s_lastGameCache, 0, sizeof(s_lastGameCache));
    memcpy(s_lastGameCache, "DEAD", 4);
    invalidateAssetCache();
    
    FRESULT fr = FR_NOT_READY;
    for (int attempt = 0; attempt < 5; attempt++)
    {
        fr = f_mount(&s_fatFS, "", 1);
        if (fr == FR_OK)
        {
            break;
        }
        sd_deinit();
        if (attempt < 4)
        {
            sleep_ms(kRetryMs[attempt]);
        }
    }

    if (fr == FR_OK)
    {
        sd_present = true;
        StatusLed::clear(StatusLedError::SD_MOUNT_FAIL);
    }
    else
    {
        sd_present = false;
        sd_deinit();
        StatusLed::report(StatusLedError::SD_MOUNT_FAIL);
    }
    
    fileListing = new listingBuilder();
    gotoRoot();
}

void DirectoryListing::unmount()
{
    closeSdioIfOpen();
    if (cover_fp.obj.fs != nullptr) f_close(&cover_fp);
    if (cheat_fp.obj.fs != nullptr) f_close(&cheat_fp);
    if (cfg_fp.obj.fs != nullptr) f_close(&cfg_fp);
    if (bg_fp.obj.fs != nullptr) f_close(&bg_fp);
    memset(&cover_fp, 0, sizeof(FIL));
    memset(&cheat_fp, 0, sizeof(FIL));
    memset(&cfg_fp, 0, sizeof(FIL));
    memset(&bg_fp, 0, sizeof(FIL));

    invalidateAssetCache();
    s_dirCountValid = false;
    s_cachedDirCount = 0;
    s_sdUsageCached = false;
    s_cachedSdTotalMB = 0;
    s_cachedSdUsedMB = 0xFFFFFFFFu;
    memset(s_lastGameCache, 0, sizeof(s_lastGameCache));
    memcpy(s_lastGameCache, "DEAD", 4);
    currentDirectory[0] = '\0';

    f_mount(nullptr, "", 0);
    memset(&s_fatFS, 0, sizeof(FATFS));
    sd_present = false;
    sd_deinit();

    if (fileListing != nullptr)
    {
        fileListing->clear();
    }
}

void DirectoryListing::closeMenuAssets()
{
    closeSdioIfOpen();
    if (cover_fp.obj.fs != nullptr) f_close(&cover_fp);
    if (cheat_fp.obj.fs != nullptr) f_close(&cheat_fp);
    if (cfg_fp.obj.fs != nullptr) f_close(&cfg_fp);
    if (bg_fp.obj.fs != nullptr) f_close(&bg_fp);
    memset(&cover_fp, 0, sizeof(FIL));
    memset(&cheat_fp, 0, sizeof(FIL));
    memset(&cfg_fp, 0, sizeof(FIL));
    memset(&bg_fp, 0, sizeof(FIL));
    invalidateAssetCache();
}

bool DirectoryListing::isSdPresent()
{
    return sd_present;
}

void DirectoryListing::markSdReadError(bool err)
{
    s_sdNeedsRemount = err;
}

bool DirectoryListing::needsRemount()
{
    return s_sdNeedsRemount;
}

bool DirectoryListing::remount(bool checkQuiesce)
{
    unmount();

    FRESULT fr = FR_NOT_READY;
    for (int attempt = 0; attempt < 5; attempt++)
    {
        fr = f_mount(&s_fatFS, "", 1);
        if (fr == FR_OK)
        {
            break;
        }
        sd_deinit();
        if (attempt < 4)
        {
            const uint32_t delayMs = kRetryMs[attempt];
            for (uint32_t waited = 0; waited < delayMs; waited += 5u)
            {
                if (checkQuiesce && g_ioQuiesce)
                {
                    sd_deinit();
                    return false;
                }
                sleep_ms(5);
            }
        }
    }

    if (fr == FR_OK)
    {
        sd_present = true;
        s_sdNeedsRemount = false;
        StatusLed::clear(StatusLedError::SD_MOUNT_FAIL);
    }
    else
    {
        sd_present = false;
        sd_deinit();
        StatusLed::report(StatusLedError::SD_MOUNT_FAIL);
    }

    gotoRoot();
    return sd_present;
}

void DirectoryListing::gotoRoot()
{ 
    currentDirectory[0] = '\0';
    s_dirCountValid = false;
    s_assetKind = AssetKind::NONE;
}

static bool getDirectoryEntryImpl(const uint32_t index, char* filePath, bool* isDirOut);

bool DirectoryListing::gotoDirectory(const uint32_t index)
{ 
    char newFolder[c_maxFilePathLength + 1];
    bool isDir = false;
    bool result = getDirectoryEntryImpl(index, newFolder, &isDir);
    
    if (result && isDir)
    {
        combinePaths(currentDirectory, newFolder, currentDirectory);
        s_dirCountValid = false;
        DEBUG_PRINT("gotoDirectory: %s\n", currentDirectory);
        return true;
    }
    
    DEBUG_PRINT("gotoDirectory rejected (idx=%lu, found=%d, isDir=%d)\n",
                static_cast<unsigned long>(index), result ? 1 : 0, isDir ? 1 : 0);
    return false;
}

bool DirectoryListing::getPath(const uint32_t index, char* filePath)
{ 
    char newFolder[c_maxFilePathLength + 1];
    bool result = getDirectoryEntry(index, newFolder); 
    
    if (result)
    {
        combinePaths(currentDirectory, newFolder, filePath);
    }
    
    return result;
}

void DirectoryListing::gotoParentDirectory()
{
    s_dirCountValid = false;
    uint32_t length = strnlen(currentDirectory, c_maxFilePathLength);
    if (length == 0)
    {
        return;
    }

    uint32_t position = length - 1;

    while (position > 0)
    {
        if (currentDirectory[position] == '/')
        {
            currentDirectory[position] = '\0';
            return;
        }
        
        currentDirectory[position] = '\0';
        position--;
    }

    currentDirectory[0] = '\0';
}

bool DirectoryListing::getDirectoryEntries(const uint32_t offset)
{
    DIR dir;
    FILINFO currentEntry;
    FILINFO nextEntry;
    
    if (!sd_present)
	{
		fileListing->clear();
		fileListing->addString("LST1", 1);
		fileListing->addString("No SD Card", 1);
		fileListing->addTerminator(0, 1);
		return true;
	}
    
    FRESULT res = f_opendir(&dir, currentDirectory);
    
    if (res != FR_OK)
    {
        DEBUG_PRINT("f_opendir error: (%d)\n", res);
        fileListing->clear();
        fileListing->addString("LST1", 1);
        fileListing->addTerminator(0, 0xFEFE);
        return false;
    }

    fileListing->clear();
    fileListing->addString("LST1", 1);

    uint16_t fileEntryCount = 0;
    uint16_t filesProcessed = 0;
    bool hasNext = false;
	currentEntry.fname[0] = '\0';
	
    res = f_readdir(&dir, &currentEntry);
    if (res == FR_OK && currentEntry.fname[0] != '\0')
    {
        res = f_readdir(&dir, &nextEntry);
        hasNext = (res == FR_OK && nextEntry.fname[0] != '\0');
        
        while (true)
        {
            if (g_ioQuiesce)
            {
                f_closedir(&dir);
                return false;
            }
            if (matchesListingFilter(currentEntry))
            {
                if (filesProcessed >= offset)
                {
                    if (fileListing->addString(currentEntry.fname, currentEntry.fattrib & AM_DIR ? 1 : 0) == false)
                    {
                        break;
                    }
                    fileEntryCount++;
                }
                
                filesProcessed++;
                
                if (filesProcessed >= 4096)
                {
                    hasNext = 0;
                }
            }
            
            if (hasNext == 0)
            {
                break;
            }
            
            currentEntry = nextEntry;
            res = f_readdir(&dir, &nextEntry);
            hasNext = (res == FR_OK && nextEntry.fname[0] != '\0');
        }
    }
    
    if (offset == 0)
    {
        uint16_t totalCount;
        if (!hasNext)
        {
            totalCount = filesProcessed;
            s_cachedDirCount = totalCount;
            s_dirCountValid = true;
        }
        else
        {
            totalCount = getDirectoryEntriesCount();
        }
		if (totalCount)
		{
			fileListing->addTerminator(hasNext ? 1 : 0, totalCount);
		}
		else
		{
			fileListing->addTerminator(0, 0xFEFE);
		}
        DEBUG_PRINT("file count: %d\n", totalCount);
    }
    else if (fileEntryCount)
    {
		fileListing->addTerminator(hasNext ? 1 : 0, fileEntryCount);
		DEBUG_PRINT("Entry count: %d\n", fileEntryCount);
    }
    else
	{
		DEBUG_PRINT("Empty directory\n");
		fileListing->addTerminator(0, 0xFEFE);
	}
    
    f_closedir(&dir);
    return true;
}

uint16_t DirectoryListing::getDirectoryEntriesCount()
{
    if (s_dirCountValid)
    {
        return s_cachedDirCount;
    }

    DIR dir;
    FILINFO currentEntry;
    FILINFO nextEntry;
    
	if (!sd_present)
	{
		return 0;
	}
    
    FRESULT res = f_opendir(&dir, currentDirectory);
    
    if (res != FR_OK)
    {
        DEBUG_PRINT("f_opendir error: (%d)\n", res);
        return 0;
    }

    uint16_t fileEntryCount = 0;
    bool hasNext = false;

    res = f_readdir(&dir, &currentEntry);
    
    if (res == FR_OK && currentEntry.fname[0] != '\0')
    {
        res = f_readdir(&dir, &nextEntry);
        hasNext = (res == FR_OK && nextEntry.fname[0] != '\0');
        
        while (true)
        {
            if (g_ioQuiesce)
            {
                f_closedir(&dir);
                return 0;
            }
            if (matchesListingFilter(currentEntry))
            {
				fileEntryCount++;
				
				if (fileEntryCount >= 4096)
				{
					hasNext = 0;
				}
            }
            
            if (hasNext == 0)
            {
                break;
            }
            
            currentEntry = nextEntry;
            res = f_readdir(&dir, &nextEntry);
            hasNext = (res == FR_OK && nextEntry.fname[0] != '\0');
        }
    }
    
    f_closedir(&dir);
    s_cachedDirCount = fileEntryCount;
    s_dirCountValid = true;
    return fileEntryCount;
}

uint16_t* __time_critical_func(DirectoryListing::getFileListingData)()
{
    return fileListing->getData();
}

// Private

void DirectoryListing::combinePaths(const char* filePath1, const char* filePath2, char* newPath)
{ 
    if (!filePath1 || !filePath2 || !newPath)
    {
        return;
    }

    // Build the result directly into newPath (which may alias filePath1) and
    // always keep it NUL-terminated. The previous strncpy/strncat chain could
    // run past the end of a 256-byte buffer for long paths.
    constexpr size_t c_maxLen = c_maxFilePathLength;

    size_t length = strnlen(filePath1, c_maxLen);
    if (length >= c_maxLen)
    {
        length = c_maxLen - 1;
    }

    memmove(newPath, filePath1, length);
    newPath[length] = '\0';

    if (length > 0 && (length + 1) < c_maxLen)
    {
        newPath[length++] = '/';
    }

    const size_t remaining = c_maxLen - length;
    const size_t secondLength = strnlen(filePath2, remaining);

    memcpy(newPath + length, filePath2, secondLength);
    newPath[length + secondLength] = '\0';
}

static bool getDirectoryEntryImpl(const uint32_t index, char* filePath, bool* isDirOut)
{
    if (isDirOut)
    {
        *isDirOut = false;
    }
    if (index >= 4096)
    {
        return false;
    }

    DIR dir;
    FILINFO currentEntry;
    FILINFO nextEntry;
    FRESULT res = f_opendir(&dir, currentDirectory);
    
    if (res != FR_OK)
    {
        DEBUG_PRINT("f_opendir error: (%d)\n", res);
        return false;
    }

    uint32_t filesProcessed = 0;

    res = f_readdir(&dir, &currentEntry);
    
    if (res == FR_OK && currentEntry.fname[0] != '\0')
    {
        res = f_readdir(&dir, &nextEntry);
        bool hasNext = (res == FR_OK && nextEntry.fname[0] != '\0');
        
        while (true)
        {
            if (matchesListingFilter(currentEntry))
            {
                if (filesProcessed == index)
                {
                    const size_t nameLength = strnlen(currentEntry.fname, c_maxFilePathLength);
                    memcpy(filePath, currentEntry.fname, nameLength);
                    filePath[nameLength] = '\0';
                    if (isDirOut)
                    {
                        *isDirOut = ((currentEntry.fattrib & AM_DIR) != 0);
                    }
                    f_closedir(&dir);
                    return true;
                }
                
                filesProcessed++;
            }
            
            if (!hasNext)
            {
                break;
            }
            
            currentEntry = nextEntry;
            res = f_readdir(&dir, &nextEntry);
            hasNext = (res == FR_OK && nextEntry.fname[0] != '\0');
        }
    }

    f_closedir(&dir);
    return false;
}

bool DirectoryListing::getDirectoryEntry(const uint32_t index, char* filePath)
{
    return getDirectoryEntryImpl(index, filePath, nullptr);
}

static void assetLoadPart(FIL *fp, uint32_t part, uint32_t partSize, uint8_t *dst, uint32_t &bytesOut, bool &validOut)
{
    bytesOut = 0;
    validOut = false;
    if (!fp || !fp->obj.fs)
    {
        return;
    }
    {
        const uint32_t irq = picostation::lockFileCmd();
        if (picostation::g_sdioBusy || picostation::g_sdioAcceptData || s_sdioWriteOpen || s_sdioReadOpen)
        {
            picostation::unlockFileCmd(irq);
            return;
        }
        picostation::g_assetLoading = true;
        picostation::unlockFileCmd(irq);
    }
    FRESULT fr = f_lseek(fp, static_cast<FSIZE_t>(part) * partSize);
    UINT br = 0;
    if (fr == FR_OK)
    {
        fr = f_read(fp, dst, partSize, &br);
    }
    bool aborted = false;
    {
        const uint32_t irq = picostation::lockFileCmd();
        picostation::g_assetLoading = false;
        aborted = (picostation::g_sdioBusy || picostation::g_sdioAcceptData ||
                   s_sdioWriteOpen || s_sdioReadOpen || picostation::g_assetCacheDirty);
        picostation::unlockFileCmd(irq);
    }
    if (!aborted && fr == FR_OK && br > 0)
    {
        bytesOut = br;
        validOut = true;
    }
}

static bool __attribute__((noinline)) __time_critical_func(assetCopySlotTo)(void *dst, uint32_t slotIdx, uint32_t bytes)
{
    {
        const uint32_t irq = picostation::lockFileCmd();
        if (picostation::g_sdioBusy || picostation::g_sdioAcceptData ||
            s_sdioWriteOpen || s_sdioReadOpen || picostation::g_assetCacheDirty)
        {
            picostation::unlockFileCmd(irq);
            return false;
        }
        picostation::g_assetLoading = true;
        picostation::unlockFileCmd(irq);
    }
    memcpy(dst, s_sharedArena.asset.slot[slotIdx], bytes);
    {
        const uint32_t irq = picostation::lockFileCmd();
        picostation::g_assetLoading = false;
        picostation::unlockFileCmd(irq);
    }
    return true;
}

static void assetSetup(AssetKind kind, FIL *fp, uint32_t partSize)
{
    if (isSdioArenaLocked())
    {
        invalidateAssetCache();
        return;
    }
    (void)consumeAssetCacheDirty();
    s_assetKind = kind;
    s_assetCur = 0;
    assetLoadPart(fp, 0, partSize, s_sharedArena.asset.slot[0], s_assetBytes[0], s_assetValid[0]);
    assetLoadPart(fp, 1, partSize, s_sharedArena.asset.slot[1], s_assetBytes[1], s_assetValid[1]);
}

static bool assetEnsure(AssetKind kind, FIL *fp, uint32_t part, uint32_t partSize)
{
    if (isSdioArenaLocked())
    {
        invalidateAssetCache();
        return false;
    }
    if (consumeAssetCacheDirty())
    {
        invalidateAssetCache();
    }
    if (s_assetKind != kind)
    {
        assetSetup(kind, fp, partSize);
    }
    if (s_assetCur != part || !s_assetValid[part & 1u])
    {
        s_assetCur = part;
        assetLoadPart(fp, part, partSize, s_sharedArena.asset.slot[part & 1u], s_assetBytes[part & 1u], s_assetValid[part & 1u]);
        assetLoadPart(fp, part + 1u, partSize, s_sharedArena.asset.slot[(part + 1u) & 1u], s_assetBytes[(part + 1u) & 1u], s_assetValid[(part + 1u) & 1u]);
    }
    return s_assetValid[part & 1u];
}

static void assetAdvanceAndPrefetch(FIL *fp, uint32_t partSize)
{
    if (isSdioArenaLocked())
    {
        invalidateAssetCache();
        return;
    }
    const uint32_t done = s_assetCur;
    assetLoadPart(fp, done + 2u, partSize, s_sharedArena.asset.slot[done & 1u], s_assetBytes[done & 1u], s_assetValid[done & 1u]);
    s_assetCur = done + 1u;
}

void DirectoryListing::openCover(const uint32_t index)
{
    invalidateAssetCache();
    char filePath[c_maxFilePathLength + 1];
    
    if (cover_fp.obj.fs)
	{
		f_close(&cover_fp);
		memset(&cover_fp, 0, sizeof(FIL));
	}
	
    if (!sd_present || isSdioArenaLocked())
    {
		return;
	}
	
    const bool pathOk = (index == 0xFFFFu)
        ? loadLastGamePath(filePath, sizeof(filePath))
        : getPath(index, filePath);
    if (!pathOk)
    {
        return;
    }

    size_t len = strnlen(filePath, c_maxFilePathLength);

    if (len >= 4 && strcasecmp(filePath + len - 4, ".cue") == 0) // is cue file
	{
        len -= 4;
	}
	
    if (len + 4 > c_maxFilePathLength)
    {
        return;
    }

    memcpy(filePath + len, ".cov", 5);
    
	DEBUG_PRINT("openCover: %s\n", filePath);

	if (f_open(&cover_fp, filePath, FA_READ) != FR_OK)
	{
		memset(&cover_fp, 0, sizeof(FIL));
		return;
	}
	assetSetup(AssetKind::COVER, &cover_fp, 2114u);
}

uint16_t* __time_critical_func(DirectoryListing::readCover)(const uint32_t part)
{
    memset(s_transferBuf, 0, sizeof(s_transferBuf));

    if (!cover_fp.obj.fs)
    {
        s_transferBuf[0] = 'D' | ('E' << 8);
        s_transferBuf[1] = 'A' | ('D' << 8);
        return s_transferBuf;
    }

    if (assetEnsure(AssetKind::COVER, &cover_fp, part, 2114u))
    {
        (void)assetCopySlotTo(&s_transferBuf[3], part & 1u, s_assetBytes[part & 1u]);
    }
    s_transferBuf[0] = 'P' | ('A' << 8);
    s_transferBuf[1] = 'R' | ('T' << 8);
    s_transferBuf[2] = static_cast<uint16_t>(part);

    assetAdvanceAndPrefetch(&cover_fp, 2114u);
    return s_transferBuf;
}

void DirectoryListing::openCheat(const uint32_t index)
{
    invalidateAssetCache();
    char filePath[c_maxFilePathLength + 1];

    if (cheat_fp.obj.fs)
    {
        f_close(&cheat_fp);
    }

    if (!sd_present || isSdioArenaLocked())
    {
        return;
    }

    const bool pathOk = (index == 0xFFFFu)
        ? loadLastGamePath(filePath, sizeof(filePath))
        : getPath(index, filePath);
    if (!pathOk)
    {
        return;
    }

    const size_t len = strnlen(filePath, c_maxFilePathLength);
    if (len < 4 || filePath[len - 4] != '.')
    {
        return;
    }

    memcpy(filePath + len - 4, ".cht", 5);
    DEBUG_PRINT("openCheat: %s\n", filePath);
    f_open(&cheat_fp, filePath, FA_READ);
    assetSetup(AssetKind::CHEAT, &cheat_fp, 2048u);
}

uint16_t* __time_critical_func(DirectoryListing::readCheat)(const uint32_t part)
{
    memset(s_transferBuf, 0, sizeof(s_transferBuf));

    if (!cheat_fp.obj.fs)
    {
        s_transferBuf[0] = 'C' | ('H' << 8);
        s_transferBuf[1] = 'T' | ('0' << 8);
        return s_transferBuf;
    }

    uint32_t readed = 0;
    if (assetEnsure(AssetKind::CHEAT, &cheat_fp, part, 2048u))
    {
        const uint32_t bytes = s_assetBytes[part & 1u];
        if (assetCopySlotTo(&s_transferBuf[3], part & 1u, bytes))
        {
            readed = bytes;
        }
    }
    s_transferBuf[0] = 'C' | ('H' << 8);
    s_transferBuf[1] = 'T' | ('1' << 8);
    s_transferBuf[2] = static_cast<uint16_t>(readed);

    assetAdvanceAndPrefetch(&cheat_fp, 2048u);
    return s_transferBuf;
}

void DirectoryListing::openBg(void)
{
    invalidateAssetCache();
    if (bg_fp.obj.fs)
    {
        f_close(&bg_fp);
    }

    if (!sd_present || isSdioArenaLocked())
    {
        return;
    }

    DEBUG_PRINT("openBg\n");
    f_open(&bg_fp, "background.raw", FA_READ);
    assetSetup(AssetKind::BG, &bg_fp, 2316u);
}

uint16_t* __time_critical_func(DirectoryListing::readBg)(const uint32_t part)
{
    memset(s_transferBuf, 0, sizeof(s_transferBuf));

    if (!bg_fp.obj.fs)
    {
        s_transferBuf[0] = 'D' | ('E' << 8);
        s_transferBuf[1] = 'A' | ('D' << 8);
        return s_transferBuf;
    }

    uint32_t readed = 0;
    if (assetEnsure(AssetKind::BG, &bg_fp, part, 2316u))
    {
        const uint32_t bytes = s_assetBytes[part & 1u];
        if (assetCopySlotTo(&s_transferBuf[4], part & 1u, bytes))
        {
            readed = bytes;
        }
    }
    s_transferBuf[0] = 'P' | ('A' << 8);
    s_transferBuf[1] = 'R' | ('T' << 8);
    s_transferBuf[2] = static_cast<uint16_t>(part);
    s_transferBuf[3] = static_cast<uint16_t>(readed);

    assetAdvanceAndPrefetch(&bg_fp, 2316u);
    return s_transferBuf;
}

void DirectoryListing::openCfg(void)
{
    invalidateAssetCache();
    if (cfg_fp.obj.fs)
	{
		f_close(&cfg_fp);
	}
	
    if (!sd_present || isSdioArenaLocked())
    {
		return;
	}
	
	DEBUG_PRINT("openCfg\n");

	f_open(&cfg_fp, "config.ini", FA_READ);
	assetSetup(AssetKind::CFG, &cfg_fp, 2048u);
}


// ---- EXTENDED_SAVE_CFG: atomic SD config.ini write on Core 1 ----

void DirectoryListing::saveCfg(void)
{
    // snapshot + clear streaming state on EVERY path (success + error).
    // S4-A5: copy under the file-command spinlock so a new begin on Core0 cannot
    // overwrite g_saveCfgBuf while it is being read.
    static uint8_t buf[sizeof(picostation::g_saveCfgBuf) + 1];
    uint32_t len = 0;
    {
        const uint32_t irq = picostation::lockFileCmd();
        len = picostation::g_saveCfgLen;
        if (len > sizeof(picostation::g_saveCfgBuf)) len = sizeof(picostation::g_saveCfgBuf);
        for (uint32_t i = 0; i < len; i++) buf[i] = picostation::g_saveCfgBuf[i];
        picostation::g_savingCfg = false;
        picostation::g_saveCfgLen = 0;
        picostation::unlockFileCmd(irq);
    }
    __dmb();

    if (!sd_present) { return; }
    if (len == 0u || len > 512u || len > sizeof(picostation::g_saveCfgBuf)) { return; }

    buf[len] = 0;

    // size + CRC32 validate BEFORE touching SD; no partial data ever reaches config.ini
    if (!pmValidateCfgCrc(buf, len)) { return; }

    const char *tmp = "config.tmp";
    const char *dst = "config.ini";

    // close any read handle on config.ini BEFORE unlink/rename
    if (cfg_fp.obj.fs) { f_close(&cfg_fp); }

    FIL fp;
    if (f_open(&fp, tmp, FA_WRITE | FA_CREATE_ALWAYS) != FR_OK) { StatusLed::report(StatusLedError::SD_WRITE_ERROR); return; }
    UINT bw = 0;
    FRESULT wr = f_write(&fp, buf, len, &bw);
    FRESULT sy = f_sync(&fp);
    FRESULT cl = f_close(&fp);
    if (wr != FR_OK || bw != len || sy != FR_OK || cl != FR_OK) { f_unlink(tmp); StatusLed::report(StatusLedError::SD_WRITE_ERROR); return; }

    FILINFO fi;
    if (f_stat(tmp, &fi) != FR_OK || (uint32_t)fi.fsize != len) { f_unlink(tmp); StatusLed::report(StatusLedError::SD_WRITE_ERROR); return; }

    // re-close any read handle on dst before replace (safety)
    if (cfg_fp.obj.fs) { f_close(&cfg_fp); }

    // Only replace config.ini after tmp fully written + synced + verified.
    // S4-A7: rotate through a backup name so a power loss between renames keeps a
    // readable config (ini -> bak, tmp -> ini, drop bak) instead of no file at all.
    const char *bak = "config.bak";
    f_unlink(bak);
    const bool hadDst = (f_stat(dst, &fi) == FR_OK);
    if (hadDst && f_rename(dst, bak) != FR_OK) { f_unlink(tmp); StatusLed::report(StatusLedError::SD_WRITE_ERROR); return; }
    if (f_rename(tmp, dst) != FR_OK)
    {
        if (hadDst) { f_rename(bak, dst); }
        f_unlink(tmp);
        StatusLed::report(StatusLedError::SD_WRITE_ERROR);
        return;
    }
    f_unlink(bak);

    // ensure streaming state cleared; refresh read cache
    picostation::g_savingCfg = false;
    picostation::g_saveCfgLen = 0;
    __dmb();
    if (cfg_fp.obj.fs) { f_close(&cfg_fp); }
    f_open(&cfg_fp, dst, FA_READ);
    f_close(&cfg_fp);
}

uint16_t* __time_critical_func(DirectoryListing::readCfg)(void)
{
    memset(s_transferBuf, 0, sizeof(s_transferBuf));

    if (!cfg_fp.obj.fs)
    {
        s_transferBuf[0] = 'D' | ('E' << 8);
        s_transferBuf[1] = 'A' | ('D' << 8);
        return s_transferBuf;
    }

    uint32_t readed = 0;
    if (assetEnsure(AssetKind::CFG, &cfg_fp, 0, 2048u))
    {
        const uint32_t bytes = s_assetBytes[0];
        if (assetCopySlotTo(reinterpret_cast<uint8_t *>(&s_transferBuf[138]), 0u, bytes))
        {
            readed = bytes;
        }
    }
    s_transferBuf[0] = 'C' | ('F' << 8);
    s_transferBuf[1] = 'G' | ('1' << 8);
    s_transferBuf[2] = static_cast<uint16_t>(readed);

    return s_transferBuf;
}

struct __attribute__((packed)) PicoSysInfoPacket {
    char     magic[4];       // "SYS1"
    uint16_t structVer;      // 2
    uint16_t cpuClockMhz;    // RP2040/RP2350 sys clock in MHz
    int16_t  tempDeciC;      // Internal temp in 0.1 C (e.g. 385 = 38.5 C)
    uint8_t  chipId;         // 0=RP2040, 1=RP2350
    uint8_t  boardId;        // 0=PU-18, 1=PU-8
    uint8_t  overclockBuild; // 0=Stock, 1=OC
    uint8_t  scexRegion;     // 0=SCEA, 1=SCEE, 2=SCEI, 3=Universal
    uint8_t  sdPresent;      // 0/1
    uint8_t  sdFsType;       // 0=None, 1=FAT12, 2=FAT16, 3=FAT32, 4=exFAT
    uint32_t sdTotalMB;      // Total SD capacity in MB
    uint32_t sdUsedMB;       // Used SD space in MB (0xFFFFFFFF if unknown)
    uint8_t  flags;          // bit0=open-drain SCEX, bit1=SubQ CRC, bit2=LibCrypt SBI
    uint8_t  reserved[3];
    char     fwVersion[16];  // NUL-terminated firmware version
    uint16_t ramUsedKB;      // Live RP2040/RP2350 RAM used (static + heap + stack) in KB
    uint16_t ramTotalKB;     // Total SRAM in KB (264 RP2040 / 520 RP2350)
    uint16_t flashUsedKB;    // Firmware binary size in Flash (KB)
    uint16_t flashTotalKB;   // Total Flash capacity (KB)
};
static_assert(sizeof(PicoSysInfoPacket) == 52u, "PicoSysInfoPacket must be 52 bytes");

extern "C" {
extern char __flash_binary_start[];
extern char __flash_binary_end[];
extern char __end__[];
extern char __StackLimit[];
extern char __StackTop[];
}

static PicoSysInfoPacket s_sysInfo;

static inline uint16_t rdLe16(const uint8_t *p)
{
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

static inline uint32_t rdLe32(const uint8_t *p)
{
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

static void probeSdUsageOnce(void)
{
    if (!sd_present || s_fatFS.fs_type == 0 || s_fatFS.n_fatent < 2u || s_fatFS.csize == 0u)
    {
        /* Do not cache a missing/unmounted SD state */
        s_sdUsageCached   = false;
        s_cachedSdTotalMB = 0;
        s_cachedSdUsedMB  = 0xFFFFFFFFu;
        return;
    }
    if (s_sdUsageCached) return;
    s_sdUsageCached   = true;
    s_cachedSdTotalMB = 0;
    s_cachedSdUsedMB  = 0xFFFFFFFFu;

    /* FatFS stores n_fatent = nclst + 2 for FAT12, FAT16, FAT32, AND exFAT (ff.c:3475) */
    const uint32_t totalClst = static_cast<uint32_t>(s_fatFS.n_fatent - 2u);
    const uint64_t totalSectors = static_cast<uint64_t>(totalClst) * static_cast<uint64_t>(s_fatFS.csize);
    s_cachedSdTotalMB = static_cast<uint32_t>(totalSectors / 2048ull);

    uint8_t sec[512];
    if (s_fatFS.fs_type == FS_FAT32)
    {
        if (disk_read(sec, s_fatFS.volbase, 1, NULL, 0) == RES_OK)
        {
            const uint16_t fsiSec = rdLe16(sec + 48);
            if (fsiSec >= 1u && fsiSec < 64u &&
                disk_read(sec, s_fatFS.volbase + fsiSec, 1, NULL, 0) == RES_OK)
            {
                if (rdLe32(sec + 0) == 0x41615252u &&
                    rdLe32(sec + 484) == 0x61417272u &&
                    rdLe32(sec + 508) == 0xAA550000u)
                {
                    const uint32_t freeClst = rdLe32(sec + 488);
                    if (freeClst != 0xFFFFFFFFu && freeClst <= totalClst)
                    {
                        const uint32_t usedClst = totalClst - freeClst;
                        const uint64_t usedSectors = static_cast<uint64_t>(usedClst) * static_cast<uint64_t>(s_fatFS.csize);
                        s_cachedSdUsedMB = static_cast<uint32_t>(usedSectors / 2048ull);
                    }
                }
            }
        }
    }
#if FF_FS_EXFAT
    else if (s_fatFS.fs_type == FS_EXFAT && s_fatFS.bitbase != 0)
    {
        const uint32_t bitmapBytes   = (totalClst + 7u) / 8u;
        const uint32_t bitmapSectors = (bitmapBytes + 511u) / 512u;
        if (bitmapSectors <= 8192u)
        {
            uint32_t usedClst = 0;
            uint32_t remClst  = totalClst;
            bool ok = true;
            for (uint32_t s = 0; s < bitmapSectors && remClst > 0u; s++)
            {
                if (disk_read(sec, s_fatFS.bitbase + s, 1, NULL, 0) != RES_OK)
                {
                    ok = false;
                    break;
                }
                const uint32_t bytesInSec = (remClst >= 4096u) ? 512u : ((remClst + 7u) / 8u);
                for (uint32_t i = 0; i < bytesInSec; i++)
                {
                    uint8_t b = sec[i];
                    if (remClst < 8u)
                    {
                        b &= static_cast<uint8_t>((1u << remClst) - 1u);
                        usedClst += static_cast<uint32_t>(__builtin_popcount(b));
                        remClst = 0;
                        break;
                    }
                    usedClst += static_cast<uint32_t>(__builtin_popcount(b));
                    remClst -= 8u;
                }
            }
            if (ok)
            {
                const uint64_t usedSectors = static_cast<uint64_t>(usedClst) * static_cast<uint64_t>(s_fatFS.csize);
                s_cachedSdUsedMB = static_cast<uint32_t>(usedSectors / 2048ull);
            }
        }
    }
#endif
}

void DirectoryListing::openSysInfo(void)
{
    memset(&s_sysInfo, 0, sizeof(s_sysInfo));
    memcpy(s_sysInfo.magic, "SYS1", 4);
    s_sysInfo.structVer = 2u;
    s_sysInfo.cpuClockMhz = static_cast<uint16_t>(clock_get_hz(clk_sys) / 1000000u);

    // Exact live RP2040/RP2350 SRAM & Flash usage from Pico SDK linker symbols + newlib heap
    {
        constexpr uintptr_t kSramBase = 0x20000000u;
        const uintptr_t totalRamBytes = (reinterpret_cast<uintptr_t>(__StackTop) > kSramBase)
                                            ? (reinterpret_cast<uintptr_t>(__StackTop) - kSramBase)
                                            : (264u * 1024u);
        const uintptr_t staticBytes = (reinterpret_cast<uintptr_t>(__end__) > kSramBase)
                                          ? (reinterpret_cast<uintptr_t>(__end__) - kSramBase)
                                          : 0u;
        const uintptr_t stackBytes = (reinterpret_cast<uintptr_t>(__StackTop) > reinterpret_cast<uintptr_t>(__StackLimit))
                                         ? (reinterpret_cast<uintptr_t>(__StackTop) - reinterpret_cast<uintptr_t>(__StackLimit))
                                         : 0u;
        const struct mallinfo mi = mallinfo();
        const uintptr_t heapBytes = (mi.uordblks > 0) ? static_cast<uintptr_t>(mi.uordblks) : 0u;
        uintptr_t usedRamBytes = staticBytes + heapBytes + stackBytes;
        if (usedRamBytes > totalRamBytes) usedRamBytes = totalRamBytes;

        s_sysInfo.ramTotalKB = static_cast<uint16_t>(totalRamBytes / 1024u);
        s_sysInfo.ramUsedKB  = static_cast<uint16_t>((usedRamBytes + 512u) / 1024u);

        const uintptr_t flashUsedBytes = (reinterpret_cast<uintptr_t>(__flash_binary_end) > reinterpret_cast<uintptr_t>(__flash_binary_start))
                                             ? (reinterpret_cast<uintptr_t>(__flash_binary_end) - reinterpret_cast<uintptr_t>(__flash_binary_start))
                                             : 0u;
        s_sysInfo.flashUsedKB = static_cast<uint16_t>((flashUsedBytes + 512u) / 1024u);
#ifdef PICO_FLASH_SIZE_BYTES
        s_sysInfo.flashTotalKB = static_cast<uint16_t>(PICO_FLASH_SIZE_BYTES / 1024u);
#else
        s_sysInfo.flashTotalKB = 2048u;
#endif
    }

    if (!s_adcTempInit)
    {
        adc_init();
        adc_set_temp_sensor_enabled(true);
        s_adcTempInit = true;
    }
#ifdef ADC_TEMPERATURE_CHANNEL_NUM
    adc_select_input(ADC_TEMPERATURE_CHANNEL_NUM);
#else
    adc_select_input(4u);
#endif
    (void)adc_read(); // discard first sample after channel switch
    uint32_t rawSum = 0;
    for (int i = 0; i < 4; i++)
    {
        rawSum += adc_read();
    }
    const uint32_t rawAvg = rawSum >> 2;
    // RP2040/RP2350 datasheet: T = 27 - (V - 0.706) / 0.001721 (Vref = 3.3V, 12-bit ADC)
    const uint64_t voltageUv = (static_cast<uint64_t>(rawAvg) * 3300000ull) / 4096ull;
    const int64_t diffUv = static_cast<int64_t>(voltageUv) - 706000ll;
    int32_t deciC = 270 - static_cast<int32_t>((diffUv * 10ll) / 1721ll);
    if (deciC < -400) deciC = -400;
    if (deciC > 1250) deciC = 1250;
    s_sysInfo.tempDeciC = static_cast<int16_t>(deciC);

#if defined(PICO_RP2350)
    s_sysInfo.chipId = 1u;
#else
    s_sysInfo.chipId = 0u;
#endif

#if defined(PICOSTATION_MAINBOARD_PU8)
    s_sysInfo.boardId = 1u;
#else
    s_sysInfo.boardId = 0u;
#endif

#if defined(PICOSTATION_OVERCLOCK)
    s_sysInfo.overclockBuild = 1u;
#else
    s_sysInfo.overclockBuild = 0u;
#endif

#ifdef PICOSTATION_SCEX_REGION
    s_sysInfo.scexRegion = static_cast<uint8_t>(PICOSTATION_SCEX_REGION);
#else
    s_sysInfo.scexRegion = 3u;
#endif

    uint8_t flags = (1u << 2); // LibCrypt .sbi/.lsd hardware emulation always active
#if defined(PICOSTATION_SCEX_OPEN_DRAIN)
    flags |= (1u << 0);
#endif
#if defined(PICOSTATION_SUBQ_CRC)
    flags |= (1u << 1);
#endif
    s_sysInfo.flags = flags;

    probeSdUsageOnce();
    s_sysInfo.sdPresent = sd_present ? 1u : 0u;
    s_sysInfo.sdFsType  = sd_present ? static_cast<uint8_t>(s_fatFS.fs_type) : 0u;
    s_sysInfo.sdTotalMB = s_cachedSdTotalMB;
    s_sysInfo.sdUsedMB  = s_cachedSdUsedMB;

    strncpy(s_sysInfo.fwVersion, "2.9", sizeof(s_sysInfo.fwVersion) - 1u);
}

uint16_t* __time_critical_func(DirectoryListing::readSysInfo)(void)
{
    memset(s_transferBuf, 0, sizeof(s_transferBuf));
    memcpy(s_transferBuf, &s_sysInfo, sizeof(s_sysInfo));
    return s_transferBuf;
}

void DirectoryListing::saveLastGame(const char *cuePath, uint8_t bootMode, const uint8_t *cheatMask16)
{
    if (!sd_present || !cuePath || !cuePath[0]) return;
    size_t len = strlen(cuePath);
    if (len >= c_maxFilePathLength) return;
    if (bootMode > 2u) bootMode = 0u;

    char buf[c_maxFilePathLength + 64];
    int n = snprintf(buf, sizeof(buf), "%s\nmode=%u\n", cuePath, static_cast<unsigned>(bootMode));
    if (n <= 0 || static_cast<size_t>(n) >= sizeof(buf)) return;
    size_t total = static_cast<size_t>(n);

    if (bootMode == 2u && cheatMask16 && total + 7u + 32u + 2u <= sizeof(buf))
    {
        static const char kHex[] = "0123456789ABCDEF";
        memcpy(buf + total, "cheats=", 7);
        total += 7u;
        for (size_t i = 0; i < 16u; i++)
        {
            buf[total++] = kHex[(cheatMask16[i] >> 4) & 0x0Fu];
            buf[total++] = kHex[cheatMask16[i] & 0x0Fu];
        }
        buf[total++] = '\n';
    }

    const char *tmpPath = "/lastgame.tmp";
    const char *dstPath = "/lastgame.txt";
    const char *bakPath = "/lastgame.bak";

    FIL fp;
    if (f_open(&fp, tmpPath, FA_WRITE | FA_CREATE_ALWAYS) != FR_OK) { StatusLed::report(StatusLedError::SD_WRITE_ERROR); return; }
    UINT bw = 0;
    FRESULT wr = f_write(&fp, buf, static_cast<UINT>(total), &bw);
    FRESULT sy = f_sync(&fp);
    FRESULT cl = f_close(&fp);
    if (wr != FR_OK || bw != total || sy != FR_OK || cl != FR_OK) { f_unlink(tmpPath); StatusLed::report(StatusLedError::SD_WRITE_ERROR); return; }

    // Same rotation as saveCfg(): power loss between renames keeps a readable
    // lastgame.txt (dst -> bak, tmp -> dst, drop bak) instead of none at all.
    f_unlink(bakPath);
    FILINFO fi;
    const bool hadDst = (f_stat(dstPath, &fi) == FR_OK);
    if (hadDst && f_rename(dstPath, bakPath) != FR_OK) { f_unlink(tmpPath); StatusLed::report(StatusLedError::SD_WRITE_ERROR); return; }
    if (f_rename(tmpPath, dstPath) != FR_OK)
    {
        if (hadDst) { f_rename(bakPath, dstPath); }
        f_unlink(tmpPath);
        StatusLed::report(StatusLedError::SD_WRITE_ERROR);
        return;
    }
    f_unlink(bakPath);
}

void DirectoryListing::clearLastGame(void)
{
    if (!sd_present) return;
    f_unlink("/lastgame.txt");
}

bool DirectoryListing::loadLastGamePath(char *outPath, size_t cap, uint8_t *outMode, uint8_t *outCheatMask16)
{
    if (outMode) *outMode = 0u;
    if (outCheatMask16) memset(outCheatMask16, 0, 16);
    if (!outPath || cap == 0) return false;
    outPath[0] = '\0';
    if (!sd_present) return false;

    FIL fp;
    if (f_open(&fp, "/lastgame.txt", FA_READ) != FR_OK) return false;
    char raw[384];
    UINT br = 0;
    FRESULT fr = f_read(&fp, raw, sizeof(raw) - 1, &br);
    f_close(&fp);
    if (fr != FR_OK || br == 0)
    {
        return false;
    }
    raw[br] = '\0';

    char *nl = strchr(raw, '\n');
    size_t lineLen = nl ? static_cast<size_t>(nl - raw) : static_cast<size_t>(br);
    if (lineLen >= cap) lineLen = cap - 1u;
    memcpy(outPath, raw, lineLen);
    outPath[lineLen] = '\0';
    while (lineLen > 0 && (outPath[lineLen - 1] == '\r' || outPath[lineLen - 1] == ' '))
    {
        outPath[--lineLen] = '\0';
    }
    if (lineLen == 0) return false;

    FILINFO fi;
    if (f_stat(outPath, &fi) != FR_OK || (fi.fattrib & AM_DIR))
    {
        outPath[0] = '\0';
        return false;
    }

    char *cur = nl ? (nl + 1) : nullptr;
    while (cur && *cur)
    {
        char *next = strchr(cur, '\n');
        if (next) *next++ = '\0';
        size_t clen = strlen(cur);
        while (clen > 0 && (cur[clen - 1] == '\r' || cur[clen - 1] == ' '))
        {
            cur[--clen] = '\0';
        }
        if (outMode && strncmp(cur, "mode=", 5) == 0 && cur[5] >= '0' && cur[5] <= '2')
        {
            *outMode = static_cast<uint8_t>(cur[5] - '0');
        }
        else if (outCheatMask16 && strncmp(cur, "cheats=", 7) == 0)
        {
            const char *hx = cur + 7;
            auto hexNib = [](char c) -> int {
                if (c >= '0' && c <= '9') return c - '0';
                if (c >= 'a' && c <= 'f') return c - 'a' + 10;
                if (c >= 'A' && c <= 'F') return c - 'A' + 10;
                return -1;
            };
            for (size_t i = 0; i < 16; i++)
            {
                int hi = hx[i * 2] ? hexNib(hx[i * 2]) : -1;
                int lo = (hi >= 0 && hx[i * 2 + 1]) ? hexNib(hx[i * 2 + 1]) : -1;
                if (hi < 0 || lo < 0) break;
                outCheatMask16[i] = static_cast<uint8_t>((hi << 4) | lo);
            }
        }
        cur = next;
    }
    return true;
}

void DirectoryListing::openLastGame(void)
{
    memset(s_lastGameCache, 0, sizeof(s_lastGameCache));
    char fullPath[c_maxFilePathLength + 1];
    uint8_t mode = 0u;
    uint8_t mask[16] = {0};
    if (!loadLastGamePath(fullPath, sizeof(fullPath), &mode, mask))
    {
        memcpy(s_lastGameCache, "DEAD", 4);
        return;
    }
    const char *base = strrchr(fullPath, '/');
    base = base ? (base + 1) : fullPath;
    size_t blen = strlen(base);
    if (blen > 4 &&
        (base[blen - 4] == '.') &&
        (base[blen - 3] == 'c' || base[blen - 3] == 'C') &&
        (base[blen - 2] == 'u' || base[blen - 2] == 'U') &&
        (base[blen - 1] == 'e' || base[blen - 1] == 'E'))
    {
        blen -= 4;
    }
    if (blen > 127) blen = 127;
    memcpy(s_lastGameCache, "LSTG", 4);
    s_lastGameCache[4] = static_cast<char>(mode);
    memcpy(s_lastGameCache + 5, mask, 16);
    memcpy(s_lastGameCache + 21, base, blen);
    s_lastGameCache[21 + blen] = '\0';
}

uint16_t* __time_critical_func(DirectoryListing::readLastGame)(void)
{
    memset(s_transferBuf, 0, sizeof(s_transferBuf));
    memcpy(s_transferBuf, s_lastGameCache, sizeof(s_lastGameCache));
    return s_transferBuf;
}

// ---- Bidirectional SDIO (BIOS Dumper & Memory Card Backup/Restore) ----
// All FatFS objects and path buffers are static so Core 1 stack usage stays minimal.

struct __attribute__((packed)) PicoSdioStatus
{
    char     magic[4];   // "SDI1"
    uint16_t seq;
    uint8_t  state;      // 0=IDLE,1=OK,2=ERR_NOSD,3=ERR_OPEN,4=ERR_WRITE,5=ERR_SIZE,6=ERR_NAME,7=ERR_READ
    uint8_t  op;
    uint32_t bytesDone;
    uint32_t chunkCrc32;
    uint32_t totalCrc32;
    uint32_t reserved[3];
};
static_assert(sizeof(PicoSdioStatus) == 32u, "PicoSdioStatus must be 32 bytes");

enum SdioOpCode : uint8_t
{
    kSdioOpOpenWrite   = 1,
    kSdioOpWriteChunk  = 4,
    kSdioOpCloseCommit = 5,
    kSdioOpListSaves   = 6,
    kSdioOpOpenRead    = 7,
    kSdioOpReadChunk   = 8,
    kSdioOpCloseRead   = 9,
    kSdioOpDelete      = 10
};

enum SdioStateCode : uint8_t
{
    kSdioIdle     = 0,
    kSdioOk       = 1,
    kSdioErrNoSd  = 2,
    kSdioErrOpen  = 3,
    kSdioErrWrite = 4,
    kSdioErrSize  = 5,
    kSdioErrName  = 6,
    kSdioErrRead  = 7
};

static PicoSdioStatus s_sdioStatus = { {'S','D','I','1'}, 0, kSdioIdle, 0, 0, 0, 0, {0, 0, 0} };
static uint32_t       s_sdioTotalCrc = 0xFFFFFFFFu;
static uint32_t       s_sdioPrevTotalCrc = 0xFFFFFFFFu;
static uint16_t       s_sdioExpectedChunk = 0;
static uint32_t       s_sdioBytesWritten = 0;

// Zero-RAM-cost aliases into s_sharedArena.sdio.work (aligned, typed union in slot 0).
#define s_sdioFp      (s_sharedArena.sdio.work.fp)
#define s_sdioDir     (s_sharedArena.sdio.work.dir)
#define s_sdioFi      (s_sharedArena.sdio.work.fi)
#define s_sdioTmpPath (s_sharedArena.sdio.work.tmpPath)
#define s_sdioDstPath (s_sharedArena.sdio.work.dstPath)
#define s_sdioBakPath (s_sharedArena.sdio.work.bakPath)
#define s_sdioNameBuf (s_sharedArena.sdio.work.nameBuf)

static uint32_t sdioCrc32Update(uint32_t crc, const uint8_t *data, uint32_t len)
{
    for (uint32_t i = 0; i < len; i++)
    {
        crc ^= data[i];
        for (uint8_t b = 0; b < 8u; b++)
        {
            const uint32_t mask = -(crc & 1u);
            crc = (crc >> 1) ^ (0xEDB88320u & mask);
        }
    }
    return crc;
}

static bool sdioIsSafeName(const char *name)
{
    if (!name || name[0] == '\0') return false;
    size_t len = 0;
    for (; name[len] != '\0'; len++)
    {
        if (len >= 56u) return false;
        const char c = name[len];
        const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                        (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
        if (!ok) return false;
    }
    if (name[0] == '.') return false;
    for (size_t i = 0; i + 1u < len; i++)
    {
        if (name[i] == '.' && name[i + 1u] == '.') return false;
    }
    return true;
}

static bool sdioIsMcFile(const FILINFO &fi)
{
    if ((fi.fattrib & AM_DIR) || (fi.fattrib & AM_HID)) return false;
    if (fi.fsize != 131072u) return false;
    const size_t n = strlen(fi.fname);
    if (n < 4u) return false;
    const char *ext = fi.fname + n - 4u;
    return (strcasecmp(ext, ".mcr") == 0 ||
            strcasecmp(ext, ".mcd") == 0 ||
            strcasecmp(ext, ".bin") == 0);
}

static void sdioSetStatus(uint8_t op, uint8_t state, uint32_t bytesDone, uint32_t chunkCrc, uint32_t totalCrc)
{
    memcpy(s_sdioStatus.magic, "SDI1", 4);
    s_sdioStatus.seq = static_cast<uint16_t>(s_sdioStatus.seq + 1u);
    s_sdioStatus.op = op;
    s_sdioStatus.state = state;
    s_sdioStatus.bytesDone = bytesDone;
    s_sdioStatus.chunkCrc32 = chunkCrc;
    s_sdioStatus.totalCrc32 = totalCrc;
    s_sdioStatus.reserved[0] = 0;
    s_sdioStatus.reserved[1] = 0;
    s_sdioStatus.reserved[2] = 0;
}

void DirectoryListing::closeSdioIfOpen(void)
{
    if (s_sdioWriteOpen || s_sdioReadOpen)
    {
        if (s_sdioFp.obj.fs != nullptr)
        {
            f_close(&s_sdioFp);
        }
        if (s_sdioWriteOpen && s_sdioTmpPath[0] != '\0')
        {
            f_unlink(s_sdioTmpPath);
        }
    }
    memset(&s_sdioFp, 0, sizeof(s_sdioFp));
    s_sdioWriteOpen = false;
    s_sdioReadOpen = false;
    s_sdioTmpPath[0] = '\0';
    s_sdioDstPath[0] = '\0';
    s_sdioBakPath[0] = '\0';
    s_sdioTotalCrc = 0xFFFFFFFFu;
    s_sdioPrevTotalCrc = 0xFFFFFFFFu;
    s_sdioExpectedChunk = 0;
    s_sdioBytesWritten = 0;
    invalidateAssetCache();
    {
        const uint32_t irq = picostation::lockFileCmd();
        picostation::g_sdioAcceptData = false;
        picostation::g_sdioBusy = false;
        picostation::g_sdioInExec = false;
        picostation::g_sdioBufLen = 0;
        picostation::g_assetCacheDirty = true;
        picostation::unlockFileCmd(irq);
    }
}

static bool sdioEnsureDir(const char *subDir)
{
    FRESULT mk = f_mkdir("/Dumps");
    if (mk != FR_OK && mk != FR_EXIST)
    {
        return false;
    }
    mk = f_mkdir(subDir);
    return (mk == FR_OK || mk == FR_EXIST);
}

static void sdioCleanupOrphanTmps(const char *dir)
{
    for (int pass = 0; pass < 16; pass++)
    {
        bool removed = false;
        if (f_opendir(&s_sdioDir, dir) != FR_OK)
        {
            return;
        }
        while (f_readdir(&s_sdioDir, &s_sdioFi) == FR_OK && s_sdioFi.fname[0] != '\0')
        {
            if (s_sdioFi.fattrib & AM_DIR) continue;
            const size_t n = strlen(s_sdioFi.fname);
            if (n > 4u && strcasecmp(s_sdioFi.fname + n - 4u, ".tmp") == 0)
            {
                snprintf(s_sdioTmpPath, sizeof(s_sdioTmpPath), "%s/%s", dir, s_sdioFi.fname);
                removed = true;
                break;
            }
        }
        f_closedir(&s_sdioDir);
        if (!removed) break;
        f_unlink(s_sdioTmpPath);
        s_sdioTmpPath[0] = '\0';
    }
}

void DirectoryListing::execSdio(uint16_t cmdArg)
{
    invalidateAssetCache();
    (void)consumeAssetCacheDirty();
    const uint8_t op = static_cast<uint8_t>((cmdArg >> 12) & 0x0Fu);
    const uint16_t param = static_cast<uint16_t>(cmdArg & 0x0FFFu);

    uint32_t len = 0;
    {
        const uint32_t irq = picostation::lockFileCmd();
        len = picostation::g_sdioBufLen;
        if (len > sizeof(picostation::g_sdioBuf)) len = sizeof(picostation::g_sdioBuf);
        picostation::g_sdioAcceptData = false;
        picostation::unlockFileCmd(irq);
    }
    __dmb();

    uint8_t *buf = const_cast<uint8_t *>(picostation::g_sdioBuf);

    if (!sd_present)
    {
        closeSdioIfOpen();
        sdioSetStatus(op, kSdioErrNoSd, 0, 0, 0);
        return;
    }

    switch (op)
    {
        case kSdioOpOpenWrite:
        {
            closeSdioIfOpen();
            size_t n = (len < sizeof(s_sdioNameBuf) - 1u) ? len : (sizeof(s_sdioNameBuf) - 1u);
            memcpy(s_sdioNameBuf, buf, n);
            s_sdioNameBuf[n] = '\0';
            if (!sdioIsSafeName(s_sdioNameBuf))
            {
                sdioSetStatus(op, kSdioErrName, 0, 0, 0);
                return;
            }
            const char *dir = (param == 0u) ? "/Dumps/BIOS" : "/Dumps/MemoryCards";
            if (!sdioEnsureDir(dir))
            {
                sdioSetStatus(op, kSdioErrOpen, 0, 0, 0);
                return;
            }
            sdioCleanupOrphanTmps(dir);
            snprintf(s_sdioDstPath, sizeof(s_sdioDstPath), "%s/%s", dir, s_sdioNameBuf);
            uint32_t suffixIdx = 0u;
            if (param == 1u && f_stat(s_sdioDstPath, &s_sdioFi) == FR_OK)
            {
                const char *dot = strrchr(s_sdioNameBuf, '.');
                const size_t stemLen = dot ? static_cast<size_t>(dot - s_sdioNameBuf) : strlen(s_sdioNameBuf);
                const char *ext = dot ? dot : "";
                bool foundFree = false;
                for (uint32_t s = 1u; s <= 99u; s++)
                {
                    snprintf(s_sdioDstPath, sizeof(s_sdioDstPath), "%s/%.*s_%02u%s",
                             dir, static_cast<int>(stemLen), s_sdioNameBuf, static_cast<unsigned>(s), ext);
                    if (f_stat(s_sdioDstPath, &s_sdioFi) != FR_OK)
                    {
                        suffixIdx = s;
                        foundFree = true;
                        break;
                    }
                }
                if (!foundFree)
                {
                    s_sdioDstPath[0] = '\0';
                    sdioSetStatus(op, kSdioErrOpen, 0, 0, 0);
                    return;
                }
            }
            snprintf(s_sdioTmpPath, sizeof(s_sdioTmpPath), "%s.tmp", s_sdioDstPath);
            memset(&s_sdioFp, 0, sizeof(s_sdioFp));
            if (f_open(&s_sdioFp, s_sdioTmpPath, FA_WRITE | FA_CREATE_ALWAYS) != FR_OK)
            {
                s_sdioTmpPath[0] = '\0';
                s_sdioDstPath[0] = '\0';
                sdioSetStatus(op, kSdioErrOpen, 0, 0, 0);
                return;
            }
            s_sdioWriteOpen = true;
            s_sdioTotalCrc = 0xFFFFFFFFu;
            s_sdioPrevTotalCrc = 0xFFFFFFFFu;
            s_sdioExpectedChunk = 0;
            s_sdioBytesWritten = 0;
            sdioSetStatus(op, kSdioOk, suffixIdx, 0, 0);
            break;
        }

        case kSdioOpWriteChunk:
        {
            if (!s_sdioWriteOpen || s_sdioFp.obj.fs == nullptr)
            {
                sdioSetStatus(op, kSdioErrOpen, 0, 0, 0);
                return;
            }
            if (len == 0u || len > 2048u || param > 255u)
            {
                sdioSetStatus(op, kSdioErrSize, s_sdioBytesWritten, 0, ~s_sdioTotalCrc);
                return;
            }
            const bool isNext = (param == s_sdioExpectedChunk);
            const bool isRetryPrev = (s_sdioExpectedChunk > 0u && param == static_cast<uint16_t>(s_sdioExpectedChunk - 1u));
            if (!isNext && !isRetryPrev)
            {
                sdioSetStatus(op, kSdioErrSize, s_sdioBytesWritten, 0, ~s_sdioTotalCrc);
                return;
            }
            const FSIZE_t off = static_cast<FSIZE_t>(param) * 2048u;
            if (f_tell(&s_sdioFp) != off)
            {
                if (f_lseek(&s_sdioFp, off) != FR_OK)
                {
                    sdioSetStatus(op, kSdioErrWrite, s_sdioBytesWritten, 0, ~s_sdioTotalCrc);
                    return;
                }
            }
            const uint32_t chunkCrc = pmCrc32(buf, len);
            UINT bw = 0;
            if (f_write(&s_sdioFp, buf, len, &bw) != FR_OK || bw != len)
            {
                sdioSetStatus(op, kSdioErrWrite, s_sdioBytesWritten, chunkCrc, ~s_sdioTotalCrc);
                return;
            }
            if (isNext)
            {
                s_sdioPrevTotalCrc = s_sdioTotalCrc;
                s_sdioTotalCrc = sdioCrc32Update(s_sdioTotalCrc, buf, len);
                s_sdioExpectedChunk++;
                s_sdioBytesWritten += len;
            }
            else
            {
                s_sdioTotalCrc = sdioCrc32Update(s_sdioPrevTotalCrc, buf, len);
            }
            sdioSetStatus(op, kSdioOk, s_sdioBytesWritten, chunkCrc, ~s_sdioTotalCrc);
            break;
        }

        case kSdioOpCloseCommit:
        {
            const uint32_t finalCrc = ~s_sdioTotalCrc;
            const uint32_t finalBytes = s_sdioBytesWritten;
            if (!s_sdioWriteOpen || s_sdioFp.obj.fs == nullptr)
            {
                closeSdioIfOpen();
                sdioSetStatus(op, (param != 0u) ? kSdioOk : kSdioErrOpen, 0, 0, 0);
                return;
            }
            if (param != 0u)
            {
                closeSdioIfOpen();
                sdioSetStatus(op, kSdioOk, 0, 0, 0);
                return;
            }
            if (len == 8u)
            {
                const uint32_t expCrc = static_cast<uint32_t>(buf[0]) |
                                        (static_cast<uint32_t>(buf[1]) << 8) |
                                        (static_cast<uint32_t>(buf[2]) << 16) |
                                        (static_cast<uint32_t>(buf[3]) << 24);
                const uint32_t expBytes = static_cast<uint32_t>(buf[4]) |
                                          (static_cast<uint32_t>(buf[5]) << 8) |
                                          (static_cast<uint32_t>(buf[6]) << 16) |
                                          (static_cast<uint32_t>(buf[7]) << 24);
                if (expCrc != finalCrc || expBytes != finalBytes)
                {
                    closeSdioIfOpen();
                    sdioSetStatus(op, kSdioErrWrite, finalBytes, 0, finalCrc);
                    return;
                }
            }
            const FRESULT sy = f_sync(&s_sdioFp);
            const FRESULT cl = f_close(&s_sdioFp);
            memset(&s_sdioFp, 0, sizeof(s_sdioFp));
            if (sy != FR_OK || cl != FR_OK)
            {
                f_unlink(s_sdioTmpPath);
                s_sdioWriteOpen = false;
                s_sdioTmpPath[0] = '\0';
                s_sdioDstPath[0] = '\0';
                sdioSetStatus(op, kSdioErrWrite, finalBytes, 0, finalCrc);
                return;
            }
            snprintf(s_sdioBakPath, sizeof(s_sdioBakPath), "%s.bak", s_sdioDstPath);
            const bool hadDst = (f_stat(s_sdioDstPath, &s_sdioFi) == FR_OK);
            if (hadDst)
            {
                f_unlink(s_sdioBakPath);
                if (f_rename(s_sdioDstPath, s_sdioBakPath) != FR_OK)
                {
                    f_unlink(s_sdioTmpPath);
                    s_sdioWriteOpen = false;
                    s_sdioTmpPath[0] = '\0';
                    s_sdioDstPath[0] = '\0';
                    s_sdioBakPath[0] = '\0';
                    sdioSetStatus(op, kSdioErrWrite, finalBytes, 0, finalCrc);
                    return;
                }
            }
            const FRESULT rn = f_rename(s_sdioTmpPath, s_sdioDstPath);
            if (rn != FR_OK)
            {
                if (hadDst)
                {
                    f_rename(s_sdioBakPath, s_sdioDstPath);
                }
                f_unlink(s_sdioTmpPath);
                s_sdioWriteOpen = false;
                s_sdioTmpPath[0] = '\0';
                s_sdioDstPath[0] = '\0';
                s_sdioBakPath[0] = '\0';
                sdioSetStatus(op, kSdioErrWrite, finalBytes, 0, finalCrc);
                return;
            }
            if (hadDst)
            {
                f_unlink(s_sdioBakPath);
            }
            s_sdioWriteOpen = false;
            s_sdioTmpPath[0] = '\0';
            s_sdioDstPath[0] = '\0';
            s_sdioBakPath[0] = '\0';
            sdioSetStatus(op, kSdioOk, finalBytes, 0, finalCrc);
            break;
        }

        case kSdioOpListSaves:
        {
            closeSdioIfOpen();
            if (!sdioEnsureDir("/Dumps/MemoryCards"))
            {
                sdioSetStatus(op, kSdioErrOpen, 0, 0, 0);
                return;
            }
            sdioCleanupOrphanTmps("/Dumps/MemoryCards");
            memset(buf, 0, 2048u);
            memcpy(buf, "MCLS", 4);
            uint16_t count = 0;
            if (f_opendir(&s_sdioDir, "/Dumps/MemoryCards") != FR_OK)
            {
                sdioSetStatus(op, kSdioErrOpen, 0, 0, 0);
                return;
            }
            while (count < 32u)
            {
                if (f_readdir(&s_sdioDir, &s_sdioFi) != FR_OK || s_sdioFi.fname[0] == '\0')
                {
                    break;
                }
                if (!sdioIsMcFile(s_sdioFi)) continue;
                char *dst = reinterpret_cast<char *>(buf + 8u + static_cast<uint32_t>(count) * 60u);
                strncpy(dst, s_sdioFi.fname, 59u);
                dst[59] = '\0';
                count++;
            }
            f_closedir(&s_sdioDir);
            buf[4] = static_cast<uint8_t>(count & 0xFFu);
            buf[5] = static_cast<uint8_t>((count >> 8) & 0xFFu);
            buf[6] = 0;
            buf[7] = 0;
            const uint32_t irq = picostation::lockFileCmd();
            picostation::g_sdioBufLen = 2048u;
            picostation::unlockFileCmd(irq);
            sdioSetStatus(op, kSdioOk, count, pmCrc32(buf, 2048u), 0);
            break;
        }

        case kSdioOpOpenRead:
        {
            closeSdioIfOpen();
            if (f_opendir(&s_sdioDir, "/Dumps/MemoryCards") != FR_OK)
            {
                sdioSetStatus(op, kSdioErrOpen, 0, 0, 0);
                return;
            }
            uint16_t cur = 0;
            bool found = false;
            while (true)
            {
                if (f_readdir(&s_sdioDir, &s_sdioFi) != FR_OK || s_sdioFi.fname[0] == '\0')
                {
                    break;
                }
                if (!sdioIsMcFile(s_sdioFi)) continue;
                if (cur == param)
                {
                    snprintf(s_sdioDstPath, sizeof(s_sdioDstPath), "/Dumps/MemoryCards/%s", s_sdioFi.fname);
                    found = true;
                    break;
                }
                cur++;
            }
            f_closedir(&s_sdioDir);
            if (!found)
            {
                sdioSetStatus(op, kSdioErrOpen, 0, 0, 0);
                return;
            }
            memset(&s_sdioFp, 0, sizeof(s_sdioFp));
            if (f_open(&s_sdioFp, s_sdioDstPath, FA_READ) != FR_OK)
            {
                s_sdioDstPath[0] = '\0';
                sdioSetStatus(op, kSdioErrOpen, 0, 0, 0);
                return;
            }
            if (f_size(&s_sdioFp) != 131072u)
            {
                f_close(&s_sdioFp);
                memset(&s_sdioFp, 0, sizeof(s_sdioFp));
                closeSdioIfOpen();
                sdioSetStatus(op, kSdioErrSize, 0, 0, 0);
                return;
            }
            s_sdioReadOpen = true;
            sdioSetStatus(op, kSdioOk, 131072u, 0, 0);
            break;
        }

        case kSdioOpReadChunk:
        {
            if (!s_sdioReadOpen || s_sdioFp.obj.fs == nullptr)
            {
                sdioSetStatus(op, kSdioErrOpen, 0, 0, 0);
                return;
            }
            const FSIZE_t off = static_cast<FSIZE_t>(param) * 2048u;
            if (off >= 131072u || f_lseek(&s_sdioFp, off) != FR_OK)
            {
                sdioSetStatus(op, kSdioErrRead, 0, 0, 0);
                return;
            }
            UINT br = 0;
            const FRESULT rd = f_read(&s_sdioFp, buf, 2048u, &br);
            if (rd != FR_OK || br != 2048u)
            {
                sdioSetStatus(op, kSdioErrRead, static_cast<uint32_t>(off) + br, 0, 0);
                return;
            }
            const uint32_t irq = picostation::lockFileCmd();
            picostation::g_sdioBufLen = 2048u;
            picostation::unlockFileCmd(irq);
            const uint32_t chunkCrc = pmCrc32(buf, 2048u);
            sdioSetStatus(op, kSdioOk, static_cast<uint32_t>(off) + 2048u, chunkCrc, 0);
            break;
        }

        case kSdioOpCloseRead:
        {
            closeSdioIfOpen();
            sdioSetStatus(op, kSdioOk, 0, 0, 0);
            break;
        }

        case kSdioOpDelete:
        {
            // Copy filename off shared arena before closeSdioIfOpen() clears it.
            char delName[60];
            size_t n = (len < sizeof(delName) - 1u) ? len : (sizeof(delName) - 1u);
            memcpy(delName, buf, n);
            delName[n] = '\0';

            closeSdioIfOpen();
            {
                const uint32_t irq = picostation::lockFileCmd();
                picostation::g_sdioBusy = true;
                picostation::g_sdioInExec = true;
                picostation::unlockFileCmd(irq);
            }

            const size_t slen = strlen(delName);
            if (!sdioIsSafeName(delName) || slen < 5u ||
                strcasecmp(delName + slen - 4u, ".mcr") != 0)
            {
                sdioSetStatus(op, kSdioErrName, 0, 0, 0);
                return;
            }
            snprintf(s_sdioDstPath, sizeof(s_sdioDstPath), "/Dumps/MemoryCards/%s", delName);
            if (f_stat(s_sdioDstPath, &s_sdioFi) != FR_OK || (s_sdioFi.fattrib & AM_DIR))
            {
                s_sdioDstPath[0] = '\0';
                sdioSetStatus(op, kSdioErrOpen, 0, 0, 0);
                return;
            }
            const FRESULT ul = f_unlink(s_sdioDstPath);
            s_sdioDstPath[0] = '\0';
            if (ul != FR_OK)
            {
                sdioSetStatus(op, kSdioErrWrite, 0, 0, 0);
                return;
            }
            sdioSetStatus(op, kSdioOk, 0, 0, 0);
            break;
        }

        default:
            sdioSetStatus(op, kSdioErrName, 0, 0, 0);
            break;
    }
}

uint16_t* __time_critical_func(DirectoryListing::readSdioStatus)(void)
{
    memset(s_transferBuf, 0, sizeof(s_transferBuf));
    memcpy(s_transferBuf, &s_sdioStatus, sizeof(s_sdioStatus));
    return s_transferBuf;
}

uint16_t* __time_critical_func(DirectoryListing::readSdioData)(void)
{
    memset(s_transferBuf, 0, sizeof(s_transferBuf));
    memcpy(s_transferBuf, const_cast<const uint8_t *>(picostation::g_sdioBuf), 2048u);
    return s_transferBuf;
}

#undef s_sdioFp
#undef s_sdioDir
#undef s_sdioFi
#undef s_sdioTmpPath
#undef s_sdioDstPath
#undef s_sdioBakPath
#undef s_sdioNameBuf

}  // namespace picostation

