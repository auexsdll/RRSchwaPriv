/* license_secret.example.h - copy to license_secret.h and set a long secret.
 *
 *   copy 2_src_port\license_secret.example.h 2_src_port\license_secret.h
 *
 * Use the same value in tools/keygen.ps1 (it reads license_secret.h) and keep
 * the real header out of the public repository. Changing the secret invalidates
 * every key that was already issued.
 */
#ifndef SCHWA_LICENSE_SECRET_H
#define SCHWA_LICENSE_SECRET_H
#define LICENSE_SECRET "CHANGE-ME-TO-A-LONG-RANDOM-STRING"
#endif
