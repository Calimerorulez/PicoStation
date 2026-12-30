#pragma once

#include "hardware/pwm.h"
#include "hardware/timer.h"
#include "pico/multicore.h"
#include "pseudo_atomics.h"

namespace picostation {

namespace audioControlModes {
enum : unsigned int {
    NORMAL = 0b00,
    LEVELMETER = 0b01,
    PEAKMETER = 0b10,
    ALTNORMAL = 0b11,
};
}

enum class FileListingStates {
    IDLE,
    GOTO_ROOT,
    GOTO_PARENT,
    GOTO_DIRECTORY,
    GET_NEXT_CONTENTS,
    MOUNT_FILE,
    PROCESS_FILES,
    GET_COVER,
    GET_CFG,
    GET_BG,
    GET_CHEAT,
    GET_SYSINFO,
    SAVE_CFG,
    GET_LASTGAME,
    MOUNT_LASTGAME,
    PP_SCAN_SD,
    PP_MOUNT_SD,
    PP_EXIT,
    PP_GET_ART,
    SD_REMOUNT,
    SDIO_EXEC
};

enum class MenuDataKind {
    NONE,
    LISTING,
    CFG,
    COVER,
    CHEAT,
    BG,
    SYSINFO,
    LASTGAME,
    PP_META,
    PP_ART,
    SDIO
};

extern pseudoatomic<FileListingStates> g_fileListingState;
extern pseudoatomic<uint32_t> g_fileArg;
extern pseudoatomic<uint32_t> g_fileCmdSeq;
extern pseudoatomic<MenuDataKind> g_readyDataKind;

// Hardware spinlock protecting atomic dual-core transitions of
// {needFileCheckAction, g_fileArg, g_fileCmdSeq, listReadyState, g_readyDataKind}
// between Core 0 (cmd.cpp / reset) and Core 1 (i2s.cpp).
void initFileCmdLock();
uint32_t lockFileCmd();
void unlockFileCmd(uint32_t savedIrq);

static inline uint64_t fastTimeUs64() {
    uint32_t hi = timer_hw->timerawh;
    uint32_t lo;
    do {
        lo = timer_hw->timerawl;
        const uint32_t next_hi = timer_hw->timerawh;
        if (hi == next_hi) break;
        hi = next_hi;
    } while (true);
    return (static_cast<uint64_t>(hi) << 32) | lo;
}

struct PWMSettings {
    const unsigned int gpio;
    unsigned int sliceNum;
    pwm_config config;
    uint16_t wrap;
    const unsigned int clkdiv;
    const bool invert;
    uint16_t level;
};

extern pseudoatomic<bool> g_coreReady[2];
extern volatile bool g_ioQuiesce;
extern volatile bool g_ioIdleAck;

extern volatile uint8_t g_saveCfgBuf[512];
extern volatile uint32_t g_saveCfgLen;
extern volatile bool g_savingCfg;
extern uint8_t g_lastCheatMask[16];
extern volatile uint32_t g_lastCheatMaskPos;
extern volatile bool g_settingLastCheats;
extern volatile uint8_t (&g_sdioBuf)[2048];
extern volatile uint32_t g_sdioBufLen;
extern volatile uint16_t g_sdioLastWord;
extern volatile bool g_sdioAcceptData;
extern volatile bool g_sdioBusy;
extern volatile bool g_sdioInExec;
extern volatile bool g_assetCacheDirty;
extern volatile bool g_assetLoading;

extern unsigned int g_soctOffset;
extern unsigned int g_subqOffset;

extern volatile bool g_subqDelay;
extern volatile int g_subqCallbacks;
extern volatile int g_targetPlaybackSpeed;
extern volatile unsigned int g_audioCtrlMode;
extern volatile bool g_audioMuted;
extern volatile bool g_audioAttenuated;

[[noreturn]] void core0Entry();  // Reset, playback speed, Sled, soct, subq
[[noreturn]] void core1Entry();  // I2S, sdcard, modchip

void initHW();
void updatePlaybackSpeed();
void setOverclock(bool enable);
void cancelSubqAlarm();
void resetI2sDataSm();
void requestHardReset();
void reset(uint8_t resetMode = 1);
}  // namespace picostation

