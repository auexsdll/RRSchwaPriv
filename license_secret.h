/* license_secret.h - HMAC secret shared by the client and tools/keygen.ps1.
 *
 * THIS FILE IS NOT COMMITTED. Keep it on the build/key-generation machine only.
 * Publish the placeholder license_secret.example.h instead. Anyone who can read
 * this value can mint keys; it is compiled into the released EXEs as well, so
 * treat it as obfuscation, not as a strong secret.
 */
#ifndef SCHWA_LICENSE_SECRET_H
#define SCHWA_LICENSE_SECRET_H
#define LICENSE_SECRET "SchwaPriv-RobRun-2026-9f3a71c4e8b25d60"
#endif
