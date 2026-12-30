#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "gpu.h"

void pmVidTestEnter(void);
void pmVidTestLeave(void);
bool pmVidTestIsFullscreenPattern(void);
bool pmVidTestDrawAndUpdate(DMAChain *chain, const TextureInfo *font,
                            uint16_t buttons, uint16_t prevButtons,
                            void (*sfxClick)(void), void (*sfxSlide)(void));
