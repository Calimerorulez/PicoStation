#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "gpu.h"

void pmSpuTestEnter(void);
void pmSpuTestLeave(void);
bool pmSpuTestIsPlaying(void);
bool pmSpuTestDrawAndUpdate(DMAChain *chain, const TextureInfo *font,
                            uint16_t buttons, uint16_t prevButtons,
                            void (*sfxClick)(void), void (*sfxSlide)(void));
