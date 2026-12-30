#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "gpu.h"

void pmBiosDumpEnter(void);
void pmBiosDumpLeave(void);
bool pmBiosDumpIsBusy(void);
bool pmBiosDumpDrawAndUpdate(DMAChain *chain, const TextureInfo *font,
                             uint16_t buttons, uint16_t prevButtons,
                             void (*sfxClick)(void), void (*sfxSlide)(void));
