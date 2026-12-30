#include "subq.h"

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "drive_mechanics.h"
#include "disc_image.h"
#include "hardware/pio.h"
#include "hardware/timer.h"
#include "logging.h"
#include "main.pio.h"
#include "pico/time.h"
#include "picostation.h"
#include "values.h"

#if DEBUG_SUBQ
#define DEBUG_PRINT printf
#else
#define DEBUG_PRINT(...) while (0)
#endif

static inline void __time_critical_func(spinWaitUs)(uint32_t us)
{
    const uint32_t start = timer_hw->timerawl;
    while ((timer_hw->timerawl - start) < us)
    {
        tight_loop_contents();
    }
}

void __time_critical_func(picostation::SubQ::start_subq)(const int sector)
{
    if (!g_driveMechanics.isSledStopped() || g_driveMechanics.req_skip_subq())
	{
		g_driveMechanics.clear_skip_subq();
		return;
	}

    // LibCrypt (.sbi): emulate Sony CXD2510Q/CXD2545Q SubQ CRC failure (CRCF=0).
    // Drive SQSO LOW before SCOR rises and still pulse SCOR so the MC68HC05
    // keeps sector sync intact, sees CRCF=0, ignores this sector's SubQ, and
    // returns the previous valid sector on GetlocP.
    if (m_discImage->isSbiSector(sector))
    {
        pio_sm_set_enabled(PIOInstance::SUBQ, SM::SUBQ, false);
        pio_sm_clear_fifos(PIOInstance::SUBQ, SM::SUBQ);
        pio_sm_restart(PIOInstance::SUBQ, SM::SUBQ);
        pio_sm_exec(PIOInstance::SUBQ, SM::SUBQ, pio_encode_set(pio_pins, 0));
        spinWaitUs(1u);

        gpio_put(Pin::SCOR, 1);
        spinWaitUs(4u);
        gpio_put(Pin::SCOR, 0);
        return;
    }
    
    const SubQ::Data tracksubq = m_discImage->generateSubQ(sector);
    
    // SM::SUBQ is configured once in initHW()/reset(); restart via RAM PIO ops
    // (avoids 5 Flash SDK veneers per sector at 2x). Load SQSO=1 (CRCF=1) and
    // preload all 96 SubQ bits BEFORE asserting SCOR so the HC05 always sees
    // valid CRCF/SQSO on the rising edge, matching the real CXD2510Q.
    pio_sm_set_enabled(PIOInstance::SUBQ, SM::SUBQ, false);
    pio_sm_clear_fifos(PIOInstance::SUBQ, SM::SUBQ);
    pio_sm_restart(PIOInstance::SUBQ, SM::SUBQ);
    pio_sm_exec(PIOInstance::SUBQ, SM::SUBQ, pio_encode_jmp(g_subqOffset));
    pio_sm_set_enabled(PIOInstance::SUBQ, SM::SUBQ, true);
    
    const uint sub[3] = {
        (static_cast<uint32_t>(tracksubq.raw[3]) << 24) | (static_cast<uint32_t>(tracksubq.raw[2]) << 16) |
            (static_cast<uint32_t>(tracksubq.raw[1]) << 8) | static_cast<uint32_t>(tracksubq.raw[0]),
        (static_cast<uint32_t>(tracksubq.raw[7]) << 24) | (static_cast<uint32_t>(tracksubq.raw[6]) << 16) |
            (static_cast<uint32_t>(tracksubq.raw[5]) << 8) | static_cast<uint32_t>(tracksubq.raw[4]),
        (static_cast<uint32_t>(tracksubq.raw[11]) << 24) | (static_cast<uint32_t>(tracksubq.raw[10]) << 16) |
            (static_cast<uint32_t>(tracksubq.raw[9]) << 8) | static_cast<uint32_t>(tracksubq.raw[8])};
    pio_sm_put_blocking(PIOInstance::SUBQ, SM::SUBQ, sub[0]);
    pio_sm_put_blocking(PIOInstance::SUBQ, SM::SUBQ, sub[1]);
    pio_sm_put_blocking(PIOInstance::SUBQ, SM::SUBQ, sub[2]);

    // Hold SCOR HIGH for 5 us so MC68HC05G6 reliably samples the pulse across
    // all clock/phase alignments (both Stock and OC).
    gpio_put(Pin::SCOR, 1);
    spinWaitUs(5u);
    gpio_put(Pin::SCOR, 0);
    
#if DEBUG_SUBQ
	const uint8_t *d = tracksubq.raw;
	DEBUG_PRINT("%02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %d\n", d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7], d[8], d[9], sector-4500);
#endif
}

