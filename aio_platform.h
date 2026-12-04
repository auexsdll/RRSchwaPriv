/* aio_platform.h - online licence check against the SCHWAPRIV platform.
 *
 * The offline key check in aio_license.c still runs first. This module adds the
 * server-side step the owner asked for:
 *
 *   POST https://schwapriv.cc/api/verify   { key, hwid, product, version }
 *   POST https://schwapriv.cc/api/heartbeat   every 5 minutes
 *
 * The server binds the key to the first HWID it sees and answers
 * `reason: "hwid_mismatch"` for any other machine, which the launcher turns
 * into the "Schwa Watch you" warning and a Critical entry in the panel.
 */
#ifndef AIO_PLATFORM_H
#define AIO_PLATFORM_H

#include <windows.h>

/* Stable machine id (SHA-256 of the Windows MachineGuid + volume serial). */
void schwa_platform_hwid(char* out, size_t cap);

/* Result codes for verify/heartbeat. */
#define SCHWA_PLATFORM_OK       1
#define SCHWA_PLATFORM_DENIED   0
#define SCHWA_PLATFORM_OFFLINE (-1)

/* Ask the server whether this key may run on this machine.
 * reason/reason_cap receives the deny reason ("hwid_mismatch", ...). */
int schwa_platform_verify(const wchar_t* key, const wchar_t* product,
                          wchar_t* reason, size_t reason_cap);

/* Same call, used by the background heartbeat (every 3 minutes). */
int schwa_platform_heartbeat(const wchar_t* key, const wchar_t* product);

/* Silent hwid_mismatch report: fills the panel's "Culprit" record. */
void schwa_platform_report_watch(const wchar_t* key, const wchar_t* product);

/* Start the 3-minute heartbeat thread (idempotent). */
void schwa_platform_start_heartbeat(const wchar_t* key, const wchar_t* product);

#endif /* AIO_PLATFORM_H */
