/*
 * pad_host -- the host's game controllers on Windows, read on one thread.
 *
 * Two device layers, chosen by the "api" setting:
 *
 *   SDL3 gamepads (when built with SDL3): every controller SDL knows, from
 *   its built-in mappings and a gamecontrollerdb.txt (RECOMP_PAD_DB):
 *   Xbox 360/One/Series pads, an original Xbox pad behind an adapter whose
 *   driver presents it as XInput, PlayStation 3 (DsHidMini, or Sony's
 *   sixaxis.sys), 4 and 5 pads, Switch pads, and generic HID pads.
 *
 *   XInput: the four XInput user slots, as before.
 *
 * Each controller is read as an InputRaw (input_map.h) -- SDL's positional
 * names, sticks with Y up -- and the caller maps that onto the Xbox pad with
 * an InputPadMap, so remapping works the same over both layers. The reads
 * happen on a thread of this module (SDL wants one thread to own its
 * devices); the getters return the latest snapshot.
 */
#ifndef XBOX_PAD_HOST_H
#define XBOX_PAD_HOST_H

#include "input_map.h"

#ifdef __cplusplus
extern "C" {
#endif

enum { PAD_API_AUTO, PAD_API_XINPUT };

/* Start the reader (once) or switch its layer. `player1`: a device-name
 * substring that takes port 0 when connected, or NULL/"" for connection
 * order. AUTO is SDL3 when built with it, else XInput. */
void xbox_PadHostStart(int api, const char *player1);

/* Whether the build has the SDL3 layer. */
int xbox_PadHostHasSdl(void);

/* The latest state of port `port` (0-3): 1 and *raw / *packet when a
 * controller is there (the packet number changes when the state does), 0
 * when not. */
int xbox_PadHostGet(int port, InputRaw *raw, unsigned long *packet);

/* Motor speeds 0-65535 for the controller on `port`; applied by the reader. */
void xbox_PadHostRumble(int port, unsigned short low, unsigned short high);

/* The connected controllers in port order, "Name (layer)": up to `max`
 * strings of `size` bytes. Returns how many. */
int xbox_PadHostList(char *names, int size, int max);

/* Binding by pressing: Begin notes what is held now; Poll returns 1 and the
 * InputSource of the first control pressed since then (a button, a trigger
 * or a stick direction past half travel), else 0. */
void xbox_PadHostCaptureBegin(void);
int xbox_PadHostCapturePoll(int *source);

#ifdef __cplusplus
}
#endif

#endif /* XBOX_PAD_HOST_H */
