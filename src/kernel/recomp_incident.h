/*
 * Incident capture (recomp_incident.c).
 *
 * RECOMP_INCIDENT_DIR=<dir> (RECOMP_INCIDENT=0 turns it off): when something
 * goes wrong -- the process crashes, frames stop, the GPU device is lost, or
 * the user presses F10 -- one folder <dir>/<yyyymmdd-hhmmss>-<reason>/ gets
 * what each subsystem can say about that moment: a minidump (crash), the
 * guest threads' state (recomp_snapshot.c), the GPU targets at the internal
 * resolution and the frame's draws (nv2a_d3d11.c), the last seconds of audio
 * (apu_wav.c). Nothing is written until an incident; the cost meanwhile is
 * the audio ring (a copy of each audio period).
 *
 * The run log marks each one: "[INCIDENT] <reason> -> <folder>".
 */
#ifndef RECOMP_INCIDENT_H
#define RECOMP_INCIDENT_H

#ifdef __cplusplus
extern "C" {
#endif

/* Reads the environment, prunes old folders and installs the crash filter;
 * idempotent, and every function below calls it. */
void xbox_IncidentInit(void);
/* 1 when incidents are captured. */
int xbox_IncidentOn(void);
/* What the environment asks for now; xbox_IncidentFollow makes it so while the
 * title runs (the settings menu). It may take a while (old folders are
 * removed): not on a thread the title waits for. */
int xbox_IncidentWanted(void);
void xbox_IncidentFollow(void);

/* A collector writes its part into `dir`; it may defer the work to its own
 * thread (the GPU writes at the next flip). Called on the thread that raised
 * the incident, which on a crash is the faulting one: no locks a crashed
 * thread may hold. */
typedef void (*xbox_incident_fn)(const char *dir, const char *reason);
void xbox_IncidentRegister(xbox_incident_fn fn);

/* Opens a folder for `reason` (a short word: crash, stall, gpu-lost, f10) and
 * runs the collectors. At most one per reason every 30 s and 20 per run.
 * Returns the folder, or NULL when off or limited. Any thread. */
const char *xbox_Incident(const char *reason);

#ifdef __cplusplus
}
#endif

#endif
