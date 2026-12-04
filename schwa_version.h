/* schwa_version.h - build identity shared by the launcher, the updater and the
 * release tooling.
 *
 * Bump SCHWA_VERSION for every release you publish. The updater compares this
 * value with the newest GitHub release tag, so a stale value either hides an
 * update or offers the same version again.
 */
#ifndef SCHWA_VERSION_H
#define SCHWA_VERSION_H

/* Human readable version, also used as the tag comparison basis.
 * A build may override it (/DSCHWA_VERSION=...) for tests. */
#ifndef SCHWA_VERSION
#define SCHWA_VERSION   L"2.4.2"
#endif

/* Product slug on the licence platform. Every verify/heartbeat call sends this
 * so the dashboard can tell the external tools apart from the internal one. */
#ifndef SCHWA_PRODUCT_SLUG
#define SCHWA_PRODUCT_SLUG L"rob-run-external"
#endif

/* GitHub "owner/repo" that hosts the releases and revoked.txt. Leave empty to
 * disable both network checks; keys still work offline. */
#define SCHWA_UPDATE_REPO L"auexsdll/RRSchwaPriv"

/* Where users are told to ask for keys or report a revocation. */
#define SCHWA_DISCORD     L"@duygularsahte"

/* Seconds the update check may take before it is treated as offline. */
#define SCHWA_UPDATE_TIMEOUT_MS 6000

#endif /* SCHWA_VERSION_H */



