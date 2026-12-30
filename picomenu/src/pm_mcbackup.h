#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "gpu.h"

void pmMcBackupEnter(int initialSlot, int initialTab);
void pmMcBackupLeave(void);
bool pmMcBackupIsBusy(void);
bool pmMcBackupDidRestore(void);
bool pmMcBackupDrawAndUpdate(DMAChain *chain, const TextureInfo *font,
                             uint16_t buttons, uint16_t prevButtons,
                             void (*sfxClick)(void), void (*sfxSlide)(void));
