/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * unifi_gcm.h - Clean-room FIPS 197 AES-128 + NIST SP 800-38D GCM
 *
 * Self-contained implementation with zero external library dependencies.
 * Supports arbitrary IV lengths including UniFi Inform's 16-byte IV
 * (NIST SP 800-38D Section 7.1 general J0 derivation via GHASH).
 */

#ifndef UNIFI_GCM_H
#define UNIFI_GCM_H

#include <stddef.h>
#include <stdint.h>

#define UNIFI_AES128_KEY_LEN	16
#define UNIFI_GCM_TAG_LEN	16

/*
 * Encrypt plaintext and compute 16-byte GCM authentication tag.
 * ct may alias pt for in-place operation.
 */
void unifi_aes128_gcm_encrypt(const uint8_t key[16],
			      const uint8_t *iv, size_t iv_len,
			      const uint8_t *aad, size_t aad_len,
			      const uint8_t *pt, size_t pt_len,
			      uint8_t *ct, uint8_t tag[16]);

/*
 * Verify 16-byte GCM tag (constant-time) and decrypt ciphertext.
 * Returns 0 on success, -1 if authentication fails (pt is zeroed on failure).
 * pt may alias ct for in-place operation.
 */
int unifi_aes128_gcm_decrypt(const uint8_t key[16],
			     const uint8_t *iv, size_t iv_len,
			     const uint8_t *aad, size_t aad_len,
			     const uint8_t *ct, size_t ct_len,
			     const uint8_t tag[16],
			     uint8_t *pt);

#endif /* UNIFI_GCM_H */
