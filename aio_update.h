/* aio_update.h - GitHub releases update check for SchwaPriv.
 *
 * The launcher asks GitHub for the newest release of the configured
 * "owner/repo", compares its tag with SCHWA_VERSION and, if newer, offers to
 * download the executables. The replacement is done by a small batch file
 * that waits for the launcher to exit, so a running EXE is never overwritten.
 */
#ifndef AIO_UPDATE_H
#define AIO_UPDATE_H

#include <windows.h>

#define SCHWA_UPDATE_MAX_ASSETS 3

typedef struct {
    int    available;
    wchar_t tag[64];
    wchar_t notes[4096];
    /* Asset names and URLs; url[i] stays empty when that file is not shipped. */    wchar_t name[SCHWA_UPDATE_MAX_ASSETS][64];
    wchar_t url[SCHWA_UPDATE_MAX_ASSETS][1024];
} SCHWA_UPDATE;

/* Minimal blocking GET. Caller frees *out with schwa_http_free(). */
int  schwa_http_get(const wchar_t* url, char** out, DWORD* out_len);
void schwa_http_free(char* p);
int  schwa_http_download(const wchar_t* url, const wchar_t* path);
/* Blocking JSON POST; returns the HTTP status (0 = transport failure). */
int  schwa_http_post(const wchar_t* url, const char* body, char** out, DWORD* out_len);

/* The update repository ("owner/repo"). Set once from the ini at startup;
 * SCHWA_UPDATE_REPO is the compiled-in default. */
void schwa_update_set_repo(const wchar_t* repo);
const wchar_t* schwa_update_repo(void);

/* Fill `out` from the newest release. Returns 1 when the request succeeded
 * (out->available tells whether the release is newer). */
int schwa_update_check(const wchar_t* repo, SCHWA_UPDATE* out);

/* Background check. It never blocks the launcher; poll with
 * schwa_update_poll() until it returns 1. */
void schwa_update_start_check(const wchar_t* repo);
int  schwa_update_poll(SCHWA_UPDATE* out);

/* Download and schedule the replacement, then the caller should exit.
 * Returns 1 when the update helper was started. */
int schwa_update_apply(const wchar_t* exe_dir, const SCHWA_UPDATE* up);

/* Startup self-check used by every release EXE (SchwaPriv, SchwaDriver and
 * RobRunAIO): when GitHub has a newer tag the assets are downloaded and the
 * running executable is replaced. Returns 1 when an update was applied and the
 * caller must exit immediately, 0 when it should continue. */
int schwa_update_autoapply(void);

#endif /* AIO_UPDATE_H */
