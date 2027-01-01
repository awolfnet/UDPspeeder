/*
 * packet_key.cpp
 *
 * see packet_key.h
 */

#include "packet_key.h"
#include "packet.h"

static inline u64_t rotl(u64_t x, int n) {
    return (x << n) | (x >> (64 - n));
}

static inline u64_t read_le64(const unsigned char *p) {
    u64_t v = 0;
    for (int i = 7; i >= 0; i--) v = v << 8 | p[i];
    return v;
}

static inline void sip_rounds(u64_t *v, int n) {
    while (n-- > 0) {
        v[0] += v[1];
        v[1] = rotl(v[1], 13) ^ v[0];
        v[0] = rotl(v[0], 32);
        v[2] += v[3];
        v[3] = rotl(v[3], 16) ^ v[2];
        v[0] += v[3];
        v[3] = rotl(v[3], 21) ^ v[0];
        v[2] += v[1];
        v[1] = rotl(v[1], 17) ^ v[2];
        v[2] = rotl(v[2], 32);
    }
}

u64_t siphash(const unsigned char *key, const unsigned char *data, int len) {
    u64_t k0 = read_le64(key), k1 = read_le64(key + 8);
    u64_t v[4] = {k0 ^ 0x736f6d6570736575ull, k1 ^ 0x646f72616e646f6dull, k0 ^ 0x6c7967656e657261ull, k1 ^ 0x7465646279746573ull};
    int i = 0;
    for (; i + 8 <= len; i += 8) {
        u64_t m = read_le64(data + i);
        v[3] ^= m;
        sip_rounds(v, 2);
        v[0] ^= m;
    }
    u64_t m = (u64_t)len << 56;
    for (int j = 0; i + j < len; j++) m |= (u64_t)data[i + j] << (8 * j);
    v[3] ^= m;
    sip_rounds(v, 2);
    v[0] ^= m;
    v[2] ^= 0xff;
    sip_rounds(v, 4);
    return v[0] ^ v[1] ^ v[2] ^ v[3];
}

enum key_label_t { label_root = 0,
                   label_header = 1,
                   label_mask = 2,
                   label_conn = 3 };

// any number of bytes: SipHash(key, label | block number | data) for block number 0, 1, ...
static void expand(const unsigned char *key, int label, const char *data, int len, unsigned char *out, int out_len) {
    unsigned char buf[sizeof(key_string) + 2];
    assert(len >= 0 && len + 2 <= (int)sizeof(buf));
    buf[0] = (unsigned char)label;
    memcpy(buf + 2, data, len);
    for (int i = 0; i * 8 < out_len; i++) {
        buf[1] = (unsigned char)i;
        u64_t h = siphash(key, buf, len + 2);
        for (int j = 0; j < 8 && i * 8 + j < out_len; j++) out[i * 8 + j] = (unsigned char)(h >> (8 * j));
    }
}

struct fixed_keys_t {
    unsigned char root[16], header[xor_key_len], mask[16];
    fixed_keys_t() {
        const unsigned char zero[16] = {0};
        expand(zero, label_root, key_string, (int)strlen(key_string), root, sizeof(root));
        expand(root, label_header, "", 0, header, sizeof(header));
        expand(root, label_mask, "", 0, mask, sizeof(mask));
    }
};
static const fixed_keys_t &fixed_keys() {
    static const fixed_keys_t keys;  // calculated at the first packet, when -k is known
    return keys;
}

const unsigned char *get_header_key() {
    return fixed_keys().header;
}

const unsigned char *get_conn_key(u64_t client_id, u32_t key_number) {
    struct entry_t {
        int used;
        u64_t client_id;
        u32_t key_number;
        unsigned char key[xor_key_len];
    };
    // consecutive key numbers of a client have different places, the connections of one client do not push each other out
    static entry_t cache[1024];
    entry_t &e = cache[(client_id + key_number) % 1024];
    if (!e.used || e.client_id != client_id || e.key_number != key_number) {
        char data[10];
        write_u64(data, client_id);
        write_u16(data + 8, (u16_t)key_number);
        expand(fixed_keys().root, label_conn, data, sizeof(data), e.key, sizeof(e.key));
        e.used = 1;
        e.client_id = client_id;
        e.key_number = key_number;
    }
    return e.key;
}

void get_header_mask(const char *iv, int iv_len, unsigned char *mask, int len) {
    expand(fixed_keys().mask, 0, iv, iv_len, mask, len);
}
