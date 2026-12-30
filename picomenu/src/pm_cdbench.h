#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "gpu.h"

void pmCdBenchEnter(void);
void pmCdBenchLeave(void);
bool pmCdBenchIsRunning(void);
bool pmCdBenchDrawAndUpdate(DMAChain *chain, const TextureInfo *font,
                            uint16_t buttons, uint16_t prevButtons,
                            void (*sfxClick)(void), void (*sfxSlide)(void));
