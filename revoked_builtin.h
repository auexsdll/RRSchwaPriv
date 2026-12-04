/* revoked_builtin.h - istemciye gomulu iptal listesi.
 *
 * OTOMATIK URETILDI: 3_src_lang\gen_revoked_h.ps1
 * Kaynak: revoked.txt  (2 kayit)
 * Elle duzenlemeyin; anahtar iptal ettikten sonra build script'i yeniler.
 */
#ifndef SCHWA_REVOKED_BUILTIN_H
#define SCHWA_REVOKED_BUILTIN_H

#define SCHWA_REVOKED_BUILTIN_COUNT 2

/* MSVC sifir uzunluklu diziye izin vermez; en az 1 eleman tanimliyoruz. */
static const unsigned long schwa_revoked_builtin[
    SCHWA_REVOKED_BUILTIN_COUNT > 0 ? SCHWA_REVOKED_BUILTIN_COUNT : 1] = { 0x19CBE023UL, 0x4ECE1A52UL };

#endif /* SCHWA_REVOKED_BUILTIN_H */