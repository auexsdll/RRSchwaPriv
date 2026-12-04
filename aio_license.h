/* aio_license.h - offline licence keys for SchwaPriv.
 *
 * A key is signed, not looked up: the EXE can verify it without a server, and
 * an expired key stops working on its own. Revocation is handled by a small
 * text list fetched from the same GitHub repository that serves updates, so a
 * key you cancel stops working on the next launch of a machine that has seen
 * the list.
 *
 * Format (shown to the user):  SP-XXXX-XXXX-XXXX-XXXX-XXXX-XXXX-XXXX-XXXX
 * 16 bytes, hex, groups of 4. Those bytes are
 *   [0]      format version (1)
 *   [1..4]   key id, little endian    (part of the revocation list)
 *   [5..6]   issue day, little endian (days since 2020-01-01)
 *   [7..8]   expiry day, 0xFFFF = forever
 *   [9..15]  first 7 bytes of HMAC-SHA256(secret, bytes[0..8])
 *
 * The secret lives in the client too (keys must verify offline), so this stops
 * casual sharing, not a determined reverse engineer. Expiry and revocation are
 * still enforced by this code.
 */
#ifndef AIO_LICENSE_H
#define AIO_LICENSE_H

#include <windows.h>

typedef struct {
    int    valid;       /* signature and format are correct   */
    int    expired;     /* past its expiry day                */
    DWORD  key_id;
    int    issue_day;
    int    expiry_day;  /* 0xFFFF = lifetime                  */
} SCHWA_LICENSE;

/* Folder that holds license.key and the cached revoked.txt. */
const wchar_t* schwa_appdata_dir(void);

/* Parse and verify. Returns 1 when the signature is valid. */
int schwa_license_parse(const wchar_t* text, SCHWA_LICENSE* out);

/* 1 revoked, 0 not, -1 no list loaded. */
int schwa_license_is_revoked(DWORD key_id);

/* Download revoked.txt into the cache. Returns 1 on success. */
int schwa_license_refresh(const wchar_t* repo);

int schwa_license_save(const wchar_t* text);
int schwa_license_load(wchar_t* out, size_t cap);

/* Full check: saved key, or a themed prompt when there is none. Shows its own
 * dialogs and returns 1 only for an accepted key. owner may be NULL. */
int schwa_license_gate(HWND owner, const wchar_t* product);

#endif /* AIO_LICENSE_H */
