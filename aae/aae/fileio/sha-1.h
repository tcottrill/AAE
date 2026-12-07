//
// sha-1.h: SHA-1 message digest (CSHA1 class).
//
// Written from the algorithm description in FIPS PUB 180-4, "Secure Hash
// Standard", section 6.1. No code was copied from any other implementation.
//
// This file is released into the public domain. Anyone is free to copy,
// modify, publish, use, compile, sell or distribute it, in source or binary
// form, for any purpose, commercial or not, and by any means. Where a public
// domain dedication is not recognized, the same rights are granted under the
// terms of the Unlicense (https://unlicense.org) or, at your option, the
// zero-clause BSD license (0BSD). No warranty of any kind is given.
//
// Usage:
//   CSHA1 sha1;
//   const char* hex = sha1.CalculateHash(data, length);
//
// The result is the 160-bit digest as a NUL-terminated string of 40
// lowercase hexadecimal digits. It points into the CSHA1 object and stays
// valid until the next CalculateHash() call on that object.
//
// SHA-1 is used here only to identify ROM images. It is not collision
// resistant and must not be used for security.

#ifndef AAE_SHA_1_H
#define AAE_SHA_1_H

#include <cstddef>
#include <cstdint>
#include <cstring>

class CSHA1
{
public:
	CSHA1() { Start(); m_szDigest[0] = '\0'; }

	// Returns the hex SHA-1 digest of len bytes at data.
	// A null pointer or a length of zero or less hashes the empty message.
	const char* CalculateHash(const unsigned char* data, int len)
	{
		Start();
		if (data && len > 0)
			Update(data, static_cast<size_t>(len));
		Finish();
		return m_szDigest;
	}

private:
	uint32_t m_state[5];		// working hash value H0..H4
	uint64_t m_totalBytes;		// message length so far, in bytes
	uint8_t  m_block[64];		// partial input block
	size_t   m_blockUsed;		// bytes held in m_block
	char     m_szDigest[41];	// 40 hex digits + NUL

	static uint32_t Rotl(uint32_t x, unsigned n)
	{
		return (x << n) | (x >> (32 - n));
	}

	void Start()
	{
		// Initial hash value, FIPS 180-4 section 5.3.1
		m_state[0] = 0x67452301u;
		m_state[1] = 0xEFCDAB89u;
		m_state[2] = 0x98BADCFEu;
		m_state[3] = 0x10325476u;
		m_state[4] = 0xC3D2E1F0u;
		m_totalBytes = 0;
		m_blockUsed = 0;
	}

	// Processes one 512-bit block, FIPS 180-4 section 6.1.2
	void ProcessBlock(const uint8_t* p)
	{
		uint32_t w[80];
		for (int t = 0; t < 16; ++t)
		{
			w[t] = (uint32_t(p[t * 4]) << 24) | (uint32_t(p[t * 4 + 1]) << 16)
			     | (uint32_t(p[t * 4 + 2]) << 8) | uint32_t(p[t * 4 + 3]);
		}
		for (int t = 16; t < 80; ++t)
			w[t] = Rotl(w[t - 3] ^ w[t - 8] ^ w[t - 14] ^ w[t - 16], 1);

		uint32_t a = m_state[0];
		uint32_t b = m_state[1];
		uint32_t c = m_state[2];
		uint32_t d = m_state[3];
		uint32_t e = m_state[4];

		for (int t = 0; t < 80; ++t)
		{
			uint32_t f, k;
			if (t < 20)      { f = (b & c) | (~b & d);          k = 0x5A827999u; }
			else if (t < 40) { f = b ^ c ^ d;                   k = 0x6ED9EBA1u; }
			else if (t < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDCu; }
			else             { f = b ^ c ^ d;                   k = 0xCA62C1D6u; }

			uint32_t temp = Rotl(a, 5) + f + e + k + w[t];
			e = d;
			d = c;
			c = Rotl(b, 30);
			b = a;
			a = temp;
		}

		m_state[0] += a;
		m_state[1] += b;
		m_state[2] += c;
		m_state[3] += d;
		m_state[4] += e;
	}

	void Update(const uint8_t* data, size_t len)
	{
		m_totalBytes += len;

		// Top up a partly filled block first
		if (m_blockUsed)
		{
			size_t take = 64 - m_blockUsed;
			if (take > len) take = len;
			std::memcpy(m_block + m_blockUsed, data, take);
			m_blockUsed += take;
			data += take;
			len -= take;
			if (m_blockUsed < 64)
				return;
			ProcessBlock(m_block);
			m_blockUsed = 0;
		}

		// Whole blocks straight from the input
		while (len >= 64)
		{
			ProcessBlock(data);
			data += 64;
			len -= 64;
		}

		// Keep the tail for later
		if (len)
		{
			std::memcpy(m_block, data, len);
			m_blockUsed = len;
		}
	}

	// Pads the message, FIPS 180-4 section 5.1.1, and forms the hex digest
	void Finish()
	{
		const uint64_t bitLen = m_totalBytes * 8;

		m_block[m_blockUsed++] = 0x80;
		if (m_blockUsed > 56)
		{
			std::memset(m_block + m_blockUsed, 0, 64 - m_blockUsed);
			ProcessBlock(m_block);
			m_blockUsed = 0;
		}
		std::memset(m_block + m_blockUsed, 0, 56 - m_blockUsed);
		for (int i = 0; i < 8; ++i)
			m_block[56 + i] = uint8_t(bitLen >> (56 - 8 * i));
		ProcessBlock(m_block);
		m_blockUsed = 0;

		static const char hexDigits[] = "0123456789abcdef";
		for (int i = 0; i < 5; ++i)
		{
			for (int j = 0; j < 4; ++j)
			{
				uint8_t byte = uint8_t(m_state[i] >> (24 - 8 * j));
				m_szDigest[i * 8 + j * 2]     = hexDigits[byte >> 4];
				m_szDigest[i * 8 + j * 2 + 1] = hexDigits[byte & 0x0F];
			}
		}
		m_szDigest[40] = '\0';
	}
};

#endif // AAE_SHA_1_H
