/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * unifi_gcm.c - Clean-room FIPS 197 AES-128 + NIST SP 800-38D GCM
 *
 * Implements:
 *   - AES-128 ECB block encryption (FIPS 197)
 *   - GF(2^128) multiplication with polynomial x^128 + x^7 + x^2 + x + 1
 *   - GHASH and GCTR (NIST SP 800-38D)
 *   - Both 96-bit IV fast path and general IV length (e.g. 128-bit IV used by
 *     UniFi Inform v0 GCM packets)
 */

#include "unifi_gcm.h"
#include <string.h>

static const uint8_t aes_sbox[256] = {
	0x63,0x7c,0x77,0x7b,0xf2,0x6b,0x6f,0xc5,0x30,0x01,0x67,0x2b,0xfe,0xd7,0xab,0x76,
	0xca,0x82,0xc9,0x7d,0xfa,0x59,0x47,0xf0,0xad,0xd4,0xa2,0xaf,0x9c,0xa4,0x72,0xc0,
	0xb7,0xfd,0x93,0x26,0x36,0x3f,0xf7,0xcc,0x34,0xa5,0xe5,0xf1,0x71,0xd8,0x31,0x15,
	0x04,0xc7,0x23,0xc3,0x18,0x96,0x05,0x9a,0x07,0x12,0x80,0xe2,0xeb,0x27,0xb2,0x75,
	0x09,0x83,0x2c,0x1a,0x1b,0x6e,0x5a,0xa0,0x52,0x3b,0xd6,0xb3,0x29,0xe3,0x2f,0x84,
	0x53,0xd1,0x00,0xed,0x20,0xfc,0xb1,0x5b,0x6a,0xcb,0xbe,0x39,0x4a,0x4c,0x58,0xcf,
	0xd0,0xef,0xaa,0xfb,0x43,0x4d,0x33,0x85,0x45,0xf9,0x02,0x7f,0x50,0x3c,0x9f,0xa8,
	0x51,0xa3,0x40,0x8f,0x92,0x9d,0x38,0xf5,0xbc,0xb6,0xda,0x21,0x10,0xff,0xf3,0xd2,
	0xcd,0x0c,0x13,0xec,0x5f,0x97,0x44,0x17,0xc4,0xa7,0x7e,0x3d,0x64,0x5d,0x19,0x73,
	0x60,0x81,0x4f,0xdc,0x22,0x2a,0x90,0x88,0x46,0xee,0xb8,0x14,0xde,0x5e,0x0b,0xdb,
	0xe0,0x32,0x3a,0x0a,0x49,0x06,0x24,0x5c,0xc2,0xd3,0xac,0x62,0x91,0x95,0xe4,0x79,
	0xe7,0xc8,0x37,0x6d,0x8d,0xd5,0x4e,0xa9,0x6c,0x56,0xf4,0xea,0x65,0x7a,0xae,0x08,
	0xba,0x78,0x25,0x2e,0x1c,0xa6,0xb4,0xc6,0xe8,0xdd,0x74,0x1f,0x4b,0xbd,0x8b,0x8a,
	0x70,0x3e,0xb5,0x66,0x48,0x03,0xf6,0x0e,0x61,0x35,0x57,0xb9,0x86,0xc1,0x1d,0x9e,
	0xe1,0xf8,0x98,0x11,0x69,0xd9,0x8e,0x94,0x9b,0x1e,0x87,0xe9,0xce,0x55,0x28,0xdf,
	0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16
};

static const uint8_t aes_rcon[10] = {
	0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80, 0x1b, 0x36
};

static inline uint8_t xtime(uint8_t x)
{
	return (uint8_t)((x << 1) ^ ((x & 0x80) ? 0x1b : 0x00));
}

static void aes128_expand_key(const uint8_t key[16], uint8_t rk[176])
{
	int i;

	memcpy(rk, key, 16);
	for (i = 4; i < 44; i++) {
		uint8_t t0 = rk[(i - 1) * 4 + 0];
		uint8_t t1 = rk[(i - 1) * 4 + 1];
		uint8_t t2 = rk[(i - 1) * 4 + 2];
		uint8_t t3 = rk[(i - 1) * 4 + 3];

		if ((i % 4) == 0) {
			uint8_t tmp = t0;
			t0 = aes_sbox[t1] ^ aes_rcon[(i / 4) - 1];
			t1 = aes_sbox[t2];
			t2 = aes_sbox[t3];
			t3 = aes_sbox[tmp];
		}

		rk[i * 4 + 0] = rk[(i - 4) * 4 + 0] ^ t0;
		rk[i * 4 + 1] = rk[(i - 4) * 4 + 1] ^ t1;
		rk[i * 4 + 2] = rk[(i - 4) * 4 + 2] ^ t2;
		rk[i * 4 + 3] = rk[(i - 4) * 4 + 3] ^ t3;
	}
}

static void aes128_encrypt_block(const uint8_t rk[176],
				 const uint8_t in[16], uint8_t out[16])
{
	uint8_t s[16], t;
	int r, i;

	for (i = 0; i < 16; i++)
		s[i] = in[i] ^ rk[i];

	for (r = 1; r <= 10; r++) {
		/* SubBytes */
		for (i = 0; i < 16; i++)
			s[i] = aes_sbox[s[i]];

		/* ShiftRows */
		t = s[1]; s[1] = s[5]; s[5] = s[9]; s[9] = s[13]; s[13] = t;
		t = s[2]; s[2] = s[10]; s[10] = t;
		t = s[6]; s[6] = s[14]; s[14] = t;
		t = s[15]; s[15] = s[11]; s[11] = s[7]; s[7] = s[3]; s[3] = t;

		/* MixColumns (rounds 1..9) */
		if (r < 10) {
			for (i = 0; i < 16; i += 4) {
				uint8_t a0 = s[i + 0], a1 = s[i + 1];
				uint8_t a2 = s[i + 2], a3 = s[i + 3];
				uint8_t x = a0 ^ a1 ^ a2 ^ a3;

				s[i + 0] ^= x ^ xtime(a0 ^ a1);
				s[i + 1] ^= x ^ xtime(a1 ^ a2);
				s[i + 2] ^= x ^ xtime(a2 ^ a3);
				s[i + 3] ^= x ^ xtime(a3 ^ a0);
			}
		}

		/* AddRoundKey */
		for (i = 0; i < 16; i++)
			s[i] ^= rk[r * 16 + i];
	}

	memcpy(out, s, 16);
}

static void put_be64(uint8_t out[8], uint64_t v)
{
	out[0] = (uint8_t)(v >> 56);
	out[1] = (uint8_t)(v >> 48);
	out[2] = (uint8_t)(v >> 40);
	out[3] = (uint8_t)(v >> 32);
	out[4] = (uint8_t)(v >> 24);
	out[5] = (uint8_t)(v >> 16);
	out[6] = (uint8_t)(v >> 8);
	out[7] = (uint8_t)(v);
}

/* GF(2^128) multiplication Z = X * Y per NIST SP 800-38D Algorithm 1 */
static void gf128_mul(const uint8_t X[16], const uint8_t Y[16], uint8_t Z[16])
{
	uint8_t V[16];
	int i, bit;

	memset(Z, 0, 16);
	memcpy(V, Y, 16);

	for (i = 0; i < 16; i++) {
		for (bit = 7; bit >= 0; bit--) {
			uint8_t mask = (uint8_t)-((X[i] >> bit) & 1);
			uint8_t lsb;
			int j;

			for (j = 0; j < 16; j++)
				Z[j] ^= V[j] & mask;

			lsb = V[15] & 1;
			for (j = 15; j > 0; j--)
				V[j] = (uint8_t)((V[j] >> 1) | (V[j - 1] << 7));
			V[0] >>= 1;
			if (lsb)
				V[0] ^= 0xe1;
		}
	}
}

static void ghash_update(const uint8_t H[16], uint8_t Y[16],
			 const uint8_t *data, size_t len)
{
	uint8_t tmp[16];
	size_t off = 0;

	while (off < len) {
		size_t chunk = (len - off >= 16) ? 16 : (len - off);
		size_t i;

		for (i = 0; i < chunk; i++)
			Y[i] ^= data[off + i];
		gf128_mul(Y, H, tmp);
		memcpy(Y, tmp, 16);
		off += chunk;
	}
}

static void gcm_inc32(uint8_t cb[16])
{
	uint32_t ctr = ((uint32_t)cb[12] << 24) | ((uint32_t)cb[13] << 16) |
		       ((uint32_t)cb[14] << 8)  | ((uint32_t)cb[15]);
	ctr++;
	cb[12] = (uint8_t)(ctr >> 24);
	cb[13] = (uint8_t)(ctr >> 16);
	cb[14] = (uint8_t)(ctr >> 8);
	cb[15] = (uint8_t)(ctr);
}

static void gcm_derive_j0(const uint8_t H[16],
			  const uint8_t *iv, size_t iv_len,
			  uint8_t J0[16])
{
	if (iv_len == 12) {
		memcpy(J0, iv, 12);
		J0[12] = 0;
		J0[13] = 0;
		J0[14] = 0;
		J0[15] = 1;
	} else {
		uint8_t len_block[16];

		memset(J0, 0, 16);
		ghash_update(H, J0, iv, iv_len);
		memset(len_block, 0, 8);
		put_be64(len_block + 8, (uint64_t)iv_len * 8ULL);
		ghash_update(H, J0, len_block, 16);
	}
}

static void gcm_gctr(const uint8_t rk[176], const uint8_t icb[16],
		     const uint8_t *in, size_t len, uint8_t *out)
{
	uint8_t cb[16], keystream[16];
	size_t off = 0;

	memcpy(cb, icb, 16);
	while (off < len) {
		size_t chunk = (len - off >= 16) ? 16 : (len - off);
		size_t i;

		aes128_encrypt_block(rk, cb, keystream);
		for (i = 0; i < chunk; i++)
			out[off + i] = in[off + i] ^ keystream[i];
		gcm_inc32(cb);
		off += chunk;
	}
}

static void gcm_compute_tag(const uint8_t rk[176], const uint8_t H[16],
			    const uint8_t J0[16],
			    const uint8_t *aad, size_t aad_len,
			    const uint8_t *ct, size_t ct_len,
			    uint8_t tag[16])
{
	uint8_t S[16], len_block[16], ek_j0[16];
	int i;

	memset(S, 0, 16);
	if (aad && aad_len > 0)
		ghash_update(H, S, aad, aad_len);
	if (ct && ct_len > 0)
		ghash_update(H, S, ct, ct_len);

	put_be64(len_block, (uint64_t)aad_len * 8ULL);
	put_be64(len_block + 8, (uint64_t)ct_len * 8ULL);
	ghash_update(H, S, len_block, 16);

	aes128_encrypt_block(rk, J0, ek_j0);
	for (i = 0; i < 16; i++)
		tag[i] = S[i] ^ ek_j0[i];
}

void unifi_aes128_gcm_encrypt(const uint8_t key[16],
			      const uint8_t *iv, size_t iv_len,
			      const uint8_t *aad, size_t aad_len,
			      const uint8_t *pt, size_t pt_len,
			      uint8_t *ct, uint8_t tag[16])
{
	uint8_t rk[176], zero[16] = {0}, H[16], J0[16], cb[16];

	aes128_expand_key(key, rk);
	aes128_encrypt_block(rk, zero, H);
	gcm_derive_j0(H, iv, iv_len, J0);

	memcpy(cb, J0, 16);
	gcm_inc32(cb);
	if (pt_len > 0)
		gcm_gctr(rk, cb, pt, pt_len, ct);

	gcm_compute_tag(rk, H, J0, aad, aad_len, ct, pt_len, tag);
}

int unifi_aes128_gcm_decrypt(const uint8_t key[16],
			     const uint8_t *iv, size_t iv_len,
			     const uint8_t *aad, size_t aad_len,
			     const uint8_t *ct, size_t ct_len,
			     const uint8_t tag[16],
			     uint8_t *pt)
{
	uint8_t rk[176], zero[16] = {0}, H[16], J0[16], cb[16], expected[16];
	uint8_t diff = 0;
	int i;

	aes128_expand_key(key, rk);
	aes128_encrypt_block(rk, zero, H);
	gcm_derive_j0(H, iv, iv_len, J0);

	gcm_compute_tag(rk, H, J0, aad, aad_len, ct, ct_len, expected);
	for (i = 0; i < 16; i++)
		diff |= expected[i] ^ tag[i];

	if (diff != 0) {
		if (pt && ct_len > 0)
			memset(pt, 0, ct_len);
		return -1;
	}

	memcpy(cb, J0, 16);
	gcm_inc32(cb);
	if (ct_len > 0)
		gcm_gctr(rk, cb, ct, ct_len, pt);

	return 0;
}
