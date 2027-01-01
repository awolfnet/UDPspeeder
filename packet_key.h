/*
 * packet_key.h
 *
 * Keys and masks that obscure tunnel packets, all calculated from -k. see userstory/key-rotation.md
 * This is obfuscation, not encryption.
 */

#ifndef PACKET_KEY_H_
#define PACKET_KEY_H_

#include "common.h"

const int xor_key_len = 32;  // a power of 2

// SipHash-2-4 with a 16-byte key
u64_t siphash(const unsigned char *key, const unsigned char *data, int len);

// xor key for the iv and its length, the same for all packets
const unsigned char *get_header_key();
// xor key of one connection. valid until the next call
const unsigned char *get_conn_key(u64_t client_id, u32_t key_number);
// writes len bytes that hide the header of the packet with this iv
void get_header_mask(const char *iv, int iv_len, unsigned char *mask, int len);

#endif /* PACKET_KEY_H_ */
