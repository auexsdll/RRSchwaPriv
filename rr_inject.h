#ifndef RR_INJECT_H
#define RR_INJECT_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Load a DLL into the target process without user-mode OpenProcess,
 * VirtualAllocEx, WriteProcessMemory or CreateRemoteThread. The mapped driver
 * writes the path into the target and starts a thread at the target's own
 * LoadLibraryA, so the game's loader maps the DLL. No executable page is
 * created on the primary path. Returns 1 when the module appears in the
 * target's PEB.
 *
 * The historical IAT-redirection fallback is off by default: it rewrites the
 * engine's timing imports, which protected games detect. It exists for
 * diagnostics only and requires an explicit opt-in (RR_IAT_FALLBACK=1 or
 * rr_inject_set_iat_fallback(1)). */
int rr_drv_inject_dll(uint32_t pid, const char* dll_path,
                      char* error, size_t error_cap);

/* Opt in to (1) or out of (0) the IAT fallback. */
void rr_inject_set_iat_fallback(int on);
int  rr_inject_iat_fallback(void);

#ifdef __cplusplus
}
#endif

#endif
