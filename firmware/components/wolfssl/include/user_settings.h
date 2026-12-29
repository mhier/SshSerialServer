/* ESP32SerialConsole - single wolfSSL/wolfSSH configuration (SPEC-001-04).
 *
 * This file is the only place that configures wolfSSL and wolfSSH for this
 * project. Both libraries include it: the wolfssl component compiles with
 * -DWOLFSSL_USER_SETTINGS and the wolfssh component with -DWOLFSSH_USER_SETTINGS,
 * and both resolve "user_settings.h" to this file (components/wolfssl/include
 * is on their include path).
 *
 * wolfSSL is vendored at components/wolfssl (version 5.9.4, see its
 * README.md); wolfSSH is the git submodule at external/wolfssh
 * (version 1.6.0, wrapped by components/wolfssh). The vendored copy is
 * trimmed to what the build compiles: the ESP-IDF example/test trees and the
 * foreign-architecture SP-math files (sp_arm*, sp_x86_64, sp_riscv64,
 * sp_sm2_*, sp_c*, sp_dsp32) are removed; they compile to empty objects for
 * this target anyway (no SP_MATH selected).
 *
 * Configuration goals (SPEC-001-04, REQ-011-04):
 *   - TLS/DTLS surface off (SSH-only device; no certificates, no sessions);
 *   - SSH key algorithms only: Ed25519, Curve25519 KEX, ECDSA P-256/384/521,
 *     RSA (signature verification for ssh-rsa authorized keys);
 *   - AES-GCM/CTR, HMAC-SHA2, SHA-256/384/512;
 *   - weak algorithms removed at compile time: SHA-1 (MACs, DH groups,
 *     ssh-rsa SHA-1 signatures) and AES-CBC (NO_SHA, NO_AES_CBC);
 *   - interoperates with OpenSSH 9.6 and newer (verified: rsa-sha2-256/512,
 *     curve25519-sha256, aes*-gcm@openssh.com, hmac-sha2-256/512);
 *   - WOLFSSH_SCP on, WOLFSSH_SFTP off, WOLFSSH_TERM off (pty-req is accepted
 *     and ignored without terminal emulation by the generic channel-request
 *     callback in ssh_server);
 *   - debugging trimmed (only malloc-failure detail kept).
 * The accepted user-auth key types (REQ-004-03) are exactly the algorithms
 * enabled here.
 */

#ifndef ESP32SERIALCONSOLE_USER_SETTINGS_H
#define ESP32SERIALCONSOLE_USER_SETTINGS_H

#include "sdkconfig.h"

/* --- Chip and platform -----------------------------------------------------
 * WOLFSSL_ESPIDF selects the ESP-IDF entropy source (wc_GenerateSeed uses
 * esp_random(), the emulated hardware RNG) and the Espressif port;
 * WOLFSSL_ESP32 enables the ESP32 hardware acceleration for AES/SHA (QEMU
 * emulates those peripherals; SPEC-012). RSA and big-int math stay in
 * software (ESP32_USE_RSA_PRIMITIVE is deliberately not defined).
 * WOLFSSL_ESPIDF is also passed on the wolfssl component's command line;
 * undef/define keeps this file the single source without redefinition
 * warnings (the wolfssh component does not pass the flag). */
#undef WOLFSSL_ESPIDF
#define WOLFSSL_ESPIDF

#if defined(CONFIG_IDF_TARGET_ESP32)
    #define WOLFSSL_ESP32
#endif

/* --- Threading and memory --------------------------------------------------
 * SINGLE_THREADED stays defined: one SSH task multiplexes both session slots
 * non-blockingly (select loop, one wolfSSH call at a time), so wolfSSL never
 * sees two callers and needs no threading hooks (WOLFSSL_PTHREADS, mutex and
 * condition-variable callbacks stay off, SPEC-002 D1, SPEC-006). No TLS
 * session cache; small stack buffers (more heap, less stack). */
#define SINGLE_THREADED
#define NO_SESSION_CACHE
#define WOLFSSL_SMALL_STACK

/* --- TLS/DTLS off ----------------------------------------------------------
 * No legacy TLS, no TLS 1.3, no DTLS, no OpenSSL compatibility layer, no
 * session tickets: the SSH code paths never reach the TLS implementation. */
#define NO_OLD_TLS
/* WOLFSSL_TLS13, HAVE_TLS_EXTENSIONS, HAVE_SUPPORTED_CURVES, OPENSSL_EXTRA,
 * HAVE_SNI, WC_RSA_PSS, HAVE_HKDF: deliberately not defined. */

/* --- Filesystem and certificates -------------------------------------------
 * No wolfSSL filesystem access (the SCP receiver uses its own callbacks) and
 * no certificate machinery beyond what the private-key parsing needs. */
#define NO_FILESYSTEM

/* --- wolfSSH ----------------------------------------------------------------
 * WOLFSSL_WOLFSSH enables the wolfSSL side of the SSH integration (e.g.
 * wc_SSH_KDF). SCP receiver on (REQ-006-01); SFTP off (subsystem requests
 * are refused). WOLFSSH_CERTS is required for the PEM host-key path
 * (wolfSSH_CTX_UsePrivateKey_buffer with WOLFSSH_FORMAT_PEM); its certificate
 * management code is unused and dropped by the linker. */
#define WOLFSSL_WOLFSSH
#define WOLFSSH_SCP
#define WOLFSSH_CERTS
/* WOLFSSH_SFTP, WOLFSSH_TERM, WOLFSSH_TEST_SERVER, DEBUG_WOLFSSH:
 * deliberately not defined. */

/* Limit the default (massive) SSH window for an embedded target. */
#define DEFAULT_WINDOW_SZ 2000

/* --- Big-integer math ------------------------------------------------------
 * Fastmath (TFM) is the wolfSSL default and needs no extra defines; the
 * FP_MAX_BITS default of 4096 covers RSA-4096 verification. SP_MATH and the
 * SP-math files are not used. */
#define USE_FAST_MATH
#define RSA_LOW_MEM

/* --- Key algorithms (the accepted set, REQ-004-03) -------------------------
 * Ed25519 host/user keys and curve25519-sha256 KEX; ECDSA P-256/384/521 for
 * ecdsa-sha2-* user keys. RSA is enabled by default (NO_RSA / WOLFSSH_NO_RSA
 * are not defined) for ssh-rsa user keys. No Diffie-Hellman group KEX: the
 * curve25519 KEX covers it (REQ: Curve25519 KEX, SPEC-001-04). */
#define HAVE_ED25519
/* wolfSSH's internal.h enables Ed25519 support only when this is defined;
 * without it WOLFSSH_NO_ED25519 silently disables the host/user key type. */
#define WOLFSSL_ED25519_STREAMING_VERIFY
#define HAVE_CURVE25519
#define HAVE_ECC
#define HAVE_ECC384
#define HAVE_ECC521

/* --- Hashes and ciphers ----------------------------------------------------
 * SHA-256 is core; SHA-384/512 are needed for ecdsa-sha2-nistp384/521 and
 * Ed25519. AES-GCM and AES-CTR for the SSH ciphers; HMAC-SHA2 is core. */
#define WOLFSSL_SHA384
#define WOLFSSL_SHA512
#define HAVE_AESGCM
#define WOLFSSL_AES_COUNTER

/* --- Weak algorithms off (hardening) ---------------------------------------
 * wolfSSH 1.6.0 soft-disables SHA-1 and AES-CBC by default (they are not
 * advertised in KEXINIT unless WOLFSSH_NO_*_SOFT_DISABLE is defined, which
 * has the inverted meaning "do not soft-disable"). These two defines also
 * remove the implementations: NO_SHA makes wolfSSH derive WOLFSSH_NO_SHA1
 * (no hmac-sha1, no diffie-hellman-group1/14-sha1, no ssh-rsa SHA-1
 * signatures); NO_AES_CBC leaves HAVE_AES_CBC undefined, so wolfSSH derives
 * WOLFSSH_NO_AES_CBC. ssh-rsa authorized keys still authenticate via
 * rsa-sha2-256/512 (default in OpenSSH >= 8.2). */
#define NO_SHA
#define NO_AES_CBC

/* --- Debugging (trimmed) ---------------------------------------------------
 * Full debugging off; only malloc-failure detail kept. */
/* #define DEBUG_WOLFSSL */
/* #define DEBUG_WOLFSSH */
#define DEBUG_WOLFSSL_MALLOC

#endif /* ESP32SERIALCONSOLE_USER_SETTINGS_H */