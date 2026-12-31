/*
 * MCPX APU Global Processor: the title's DSP effects image on a DSP56300
 * core (apu_gp.c). RECOMP_APU_GP=1 enables it.
 */
#pragma once

#include "apu_state.h"

/* Runs one GP frame over the VP's bins and returns 1 with the front pair in
 * out, or 0 when the GP is disabled, held in reset or has no program yet
 * (the caller then mixes the bins down itself). */
int mcpx_apu_gp_frame(MCPXAPUState *d, float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME],
                      float out[2][NUM_SAMPLES_PER_FRAME]);

/* 1 when the GP is modelled here (RECOMP_APU_GP=1 and not bypassed). */
int mcpx_apu_gp_modelled(void);
/* The GP program runs: it answers the loader's commands itself. */
int mcpx_apu_gp_running(void);
/* 1 when the modelled GP owns its doorbell: its program is loaded, whether or
 * not the driver has released it from reset yet (it reads the command then). */
int mcpx_apu_gp_released(void);

/* The same frame on the GP's own thread, as the hardware runs it beside the
 * VP: submit copies the bins and starts it, returning 0 when the GP is
 * disabled or not threaded (RECOMP_APU_GP_THREAD=0; call mcpx_apu_gp_frame
 * instead). Every submit that returned 1 is followed by exactly one collect,
 * which waits for that frame and returns what mcpx_apu_gp_frame did. */
int mcpx_apu_gp_submit(MCPXAPUState *d, float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME]);
int mcpx_apu_gp_collect(float out[2][NUM_SAMPLES_PER_FRAME]);

/* Keep the GP off (1) or let it run as configured (0): RECOMP_APU_HWMIX=fx
 * (apu_fx_stage.c), which stands in for the effects image. */
void mcpx_apu_gp_set_bypass(int on);

#ifndef APU_HAVE_GP
#define mcpx_apu_gp_set_bypass(on) ((void)(on))
static inline int mcpx_apu_gp_frame_stub(void) { return 0; }
#define mcpx_apu_gp_frame(d, bins, out) ((void)(d), (void)(bins), (void)(out), mcpx_apu_gp_frame_stub())
#define mcpx_apu_gp_modelled() 0
#define mcpx_apu_gp_running() 0
#define mcpx_apu_gp_released() 0
#define mcpx_apu_gp_submit(d, bins) ((void)(d), (void)(bins), mcpx_apu_gp_frame_stub())
#define mcpx_apu_gp_collect(out) ((void)(out), mcpx_apu_gp_frame_stub())
#endif
