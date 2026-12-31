/*
 * packet.cpp
 *
 *  Created on: Sep 15, 2017
 *      Author: root
 */

#include "common.h"
#include "log.h"
#include "packet.h"
#include "packet_key.h"
#include "misc.h"
#include "client_pool.h"
#include "crc32/Crc32.h"

int iv_min = 4;
int iv_max = 32;  //< 256;
u64_t packet_send_count = 0;
u64_t dup_packet_send_count = 0;
u64_t packet_recv_count = 0;
u64_t dup_packet_recv_count = 0;

typedef u64_t anti_replay_seq_t;
int disable_replay_filter = 0;

int disable_xor = 0;

int random_drop = 0;

char key_string[1000] = "";

// int local_listen_fd=-1;

int do_obscure_old(const char *input, int in_len, char *output, int &out_len) {
    // memcpy(output,input,in_len);
    //	out_len=in_len;
    // return 0;

    int i, j, k;
    if (in_len > 65535 || in_len < 0)
        return -1;
    int iv_len = iv_min + rand() % (iv_max - iv_min);
    get_fake_random_chars(output, iv_len);
    memcpy(output + iv_len, input, in_len);

    output[iv_len + in_len] = (uint8_t)iv_len;

    output[iv_len + in_len] ^= output[0];
    output[iv_len + in_len] ^= key_string[0];

    for (i = 0, j = 0, k = 1; i < in_len; i++, j++, k++) {
        if (j == iv_len) j = 0;
        if (key_string[k] == 0) k = 0;
        output[iv_len + i] ^= output[j];
        output[iv_len + i] ^= key_string[k];
    }

    out_len = iv_len + in_len + 1;
    return 0;
}

int de_obscure_old(const char *input, int in_len, char *output, int &out_len) {
    // memcpy(output,input,in_len);
    // out_len=in_len;
    // return 0;

    int i, j, k;
    if (in_len > 65535 || in_len < 0) {
        mylog(log_debug, "in_len > 65535||in_len<0 ,  %d", in_len);
        return -1;
    }
    int iv_len = int((uint8_t)(input[in_len - 1] ^ input[0] ^ key_string[0]));
    out_len = in_len - 1 - iv_len;
    if (out_len < 0) {
        mylog(log_debug, "%d %d\n", in_len, out_len);
        return -1;
    }
    for (i = 0, j = 0, k = 1; i < in_len; i++, j++, k++) {
        if (j == iv_len) j = 0;
        if (key_string[k] == 0) k = 0;
        output[i] = input[iv_len + i] ^ input[j] ^ key_string[k];
    }
    dup_packet_recv_count++;
    return 0;
}

/*
int sendto_fd_ip_port (int fd,u32_t ip,int port,char * buf, int len,int flags)
{

        sockaddr_in tmp_sockaddr;

        memset(&tmp_sockaddr,0,sizeof(tmp_sockaddr));
        tmp_sockaddr.sin_family = AF_INET;
        tmp_sockaddr.sin_addr.s_addr = ip;
        tmp_sockaddr.sin_port = htons(uint16_t(port));

        return sendto(fd, buf,
                        len , 0,
                        (struct sockaddr *) &tmp_sockaddr,
                        sizeof(tmp_sockaddr));
}*/

int sendto_fd_addr(int fd, address_t addr, char *buf, int len, int flags) {
    return sendto(fd, buf,
                  len, 0,
                  (struct sockaddr *)&addr.inner,
                  addr.get_len());
}
/*
int sendto_ip_port (u32_t ip,int port,char * buf, int len,int flags)
{
        return sendto_fd_ip_port(local_listen_fd,ip,port,buf,len,flags);
}*/

int send_fd(int fd, char *buf, int len, int flags) {
    return send(fd, buf, len, flags);
}

int put_session_header(char *data, int &len, const session_header_t &h) {
    memmove(data + session_header_len, data, len);
    data[0] = (char)h.type;
    data[1] = (char)h.slot;
    write_u64(data + 2, h.session_id);
    write_u64(data + 10, ((u64_t)h.key_number << 48) | h.number);
    len += session_header_len;
    return 0;
}
int get_session_header(const char *data, int len, session_header_t &h) {
    if (len < session_header_len) return -1;
    h.type = (unsigned char)data[0];
    h.slot = (unsigned char)data[1];
    h.session_id = read_u64((char *)data + 2);
    u64_t n = read_u64((char *)data + 10);
    h.key_number = (u16_t)(n >> 48);
    h.number = n & (max_packet_number - 1);
    switch (h.type) {
        case pkt_c2s_data:
        case pkt_c2s_keepalive:
        case pkt_c2s_probe:
        case pkt_s2c_data:
        case pkt_s2c_data_unheard:
        case pkt_s2c_probe_reply:
            break;
        default:
            return -1;
    }
    if (h.slot >= max_slot_num) return -1;
    return 0;
}

int my_send(const dest_t &dest, char *data, int len) {
    int fec_len = len;  // for the counters, which do not include the session header and the cook overhead
    int slot_fd = -1;
    address_t *slot_addr = 0;  // server only, client sockets are connected
    if (dest.cook) {
        session_header_t h;
        h.type = dest.pkt_type;
        h.slot = dest.slot;
        h.session_id = dest.session_id;
        h.key_number = dest.key_number;
        // number and connection are chosen here and not when the packet is queued, so numbers follow the real sending
        // order, and the packet has the key of the connection it leaves on
        if (program_mode == client_mode) {
            if (dest.type == type_slot) slot_fd = client_pool.get_send_fd(dest.slot, fec_len, h.key_number);
            h.number = client_pool.next_packet_number();
        } else {
            conn_info_t *conn_info = conn_manager.find(dest.session_id);
            if (conn_info == 0) return -1;  // the client was removed while the packet was queued
            if (dest.type == type_slot) {
                slot_fd = conn_info->get_send_fd(dest.slot, fec_len, slot_addr, h.key_number);
                if (h.type == pkt_s2c_data && !conn_info->slots[dest.slot].heard_recently()) h.type = pkt_s2c_data_unheard;
            }
            h.number = conn_info->next_packet_number++;
        }
        if (dest.type == type_slot && slot_fd < 0) return -1;
        put_session_header(data, len, h);
        do_cook(data, len);
    }
    switch (dest.type) {
        case type_slot: {
            if (slot_addr) return sendto_fd_addr(slot_fd, *slot_addr, data, len, 0);
            return send_fd(slot_fd, data, len, 0);
        }
        case type_fd_addr: {
            return sendto_fd_addr(dest.inner.fd, dest.inner.fd_addr.addr, data, len, 0);
            break;
        }
        case type_fd64_addr: {
            if (!fd_manager.exist(dest.inner.fd64)) return -1;
            int fd = fd_manager.to_fd(dest.inner.fd64);

            return sendto_fd_addr(fd, dest.inner.fd64_addr.addr, data, len, 0);
            break;
        }
        case type_fd: {
            return send_fd(dest.inner.fd, data, len, 0);
            break;
        }
        case type_write_fd: {
            return write(dest.inner.fd, data, len);
            break;
        }
        case type_fd64: {
            if (!fd_manager.exist(dest.inner.fd64)) return -1;
            int fd = fd_manager.to_fd(dest.inner.fd64);

            return send_fd(fd, data, len, 0);
            break;
        }
        /*
        case type_fd64_ip_port_conv:
        {
                if(!fd_manager.exist(dest.inner.fd64)) return -1;
                int fd=fd_manager.to_fd(dest.inner.fd64);

                char *new_data;
                int new_len;

                put_conv(dest.conv,data,len,new_data,new_len);
                return sendto_fd_ip_port(fd,dest.inner.fd64_ip_port.ip_port.ip,dest.inner.fd64_ip_port.ip_port.port,new_data,new_len,0);
                break;
        }*/

        /*
        case type_fd64_conv:
        {
                char *new_data;
                int new_len;
                put_conv(dest.conv,data,len,new_data,new_len);

                if(!fd_manager.exist(dest.inner.fd64)) return -1;
                int fd=fd_manager.to_fd(dest.inner.fd64);
                return send_fd(fd,new_data,new_len,0);
        }*/
        /*
        case type_fd:
        {
                send_fd(dest.inner.fd,data,len,0);
                break;
        }*/
        default:
            assert(0 == 1);
    }
    return 0;
}

int put_conv0(u32_t conv, const char *input, int len_in, char *&output, int &len_out) {
    assert(len_in >= 0);
    static char buf[buf_len];
    output = buf;
    u32_t n_conv = htonl(conv);
    memcpy(output, &n_conv, sizeof(n_conv));
    memcpy(output + sizeof(n_conv), input, len_in);
    u32_t crc32 = (u32_t)crc32_fast(output, len_in + sizeof(crc32));
    u32_t crc32_n = htonl(crc32);
    len_out = len_in + (int)(sizeof(n_conv)) + (int)sizeof(crc32_n);
    memcpy(output + len_in + (int)(sizeof(n_conv)), &crc32_n, sizeof(crc32_n));
    return 0;
}
int get_conv0(u32_t &conv, const char *input, int len_in, char *&output, int &len_out) {
    assert(len_in >= 0);
    u32_t n_conv;
    memcpy(&n_conv, input, sizeof(n_conv));
    conv = ntohl(n_conv);
    output = (char *)input + sizeof(n_conv);
    u32_t crc32_n;
    len_out = len_in - (int)sizeof(n_conv) - (int)sizeof(crc32_n);
    if (len_out < 0) {
        mylog(log_debug, "len_out<0\n");
        return -1;
    }
    memcpy(&crc32_n, input + len_in - (int)sizeof(crc32_n), sizeof(crc32_n));
    u32_t crc32 = ntohl(crc32_n);
    if (crc32 != (u32_t)crc32_fast(input, len_in - sizeof(crc32_n))) {
        mylog(log_debug, "crc32 check failed\n");
        return -1;
    }
    return 0;
}
int put_crc32(char *s, int &len) {
    assert(len >= 0);
    // if(len<0) return -1;
    u32_t crc32 = (u32_t)crc32_fast(s, len);
    write_u32(s + len, crc32);
    len += sizeof(u32_t);

    return 0;
}

// xor with the iv, repeated, and with a key of xor_key_len bytes
static void xor_iv_and_key(char *data, int from, int to, const char *iv, int iv_len, const unsigned char *key) {
    for (int i = from, j = from % iv_len, k = 0; i < to; i++, k++) {
        data[i] ^= iv[j] ^ key[k & (xor_key_len - 1)];
        if (++j == iv_len) j = 0;
    }
}

// hides the header: xor with the iv, repeated, and with a mask that is different for every packet
static void xor_header(char *data, const char *iv, int iv_len) {
    static_assert(session_header_len <= xor_key_len, "");
    unsigned char mask[xor_key_len] = {0};
    if (!disable_xor) get_header_mask(iv, iv_len, mask, session_header_len);
    xor_iv_and_key(data, 0, session_header_len, iv, iv_len, mask);
}

static const unsigned char no_key[xor_key_len] = {0};

static const unsigned char *conn_key_of(const session_header_t &h) {
    return disable_xor ? no_key : get_conn_key(h.session_id, h.key_number);
}

// [header][data][crc32] --> the same, obscured, and [iv][iv length]. see userstory/key-rotation.md
int do_cook(char *data, int &len) {
    session_header_t h;
    int ret = get_session_header(data, len, h);
    assert(ret == 0);
    put_crc32(data, len);
    assert(len + iv_max + 1 <= buf_len);

    char *iv = data + len;
    int iv_len = random_between(iv_min, iv_max);
    get_fake_random_chars(iv, iv_len);
    xor_header(data, iv, iv_len);
    xor_iv_and_key(data, session_header_len, len, iv, iv_len, conn_key_of(h));

    iv[iv_len] = (char)iv_len;
    len += iv_len + 1;
    if (!disable_xor) {
        data[len - 1] ^= data[len - 2];
        const unsigned char *key = get_header_key();  // from the end, where the receiver starts
        for (int i = 0; i <= iv_len; i++) data[len - 1 - i] ^= key[i & (xor_key_len - 1)];
    }
    return 0;
}

int de_cook(char *data, int &len) {
    if (len < session_header_len + (int)sizeof(u32_t) + iv_min + 1) return -1;
    const unsigned char *key = disable_xor ? no_key : get_header_key();
    int iv_len = (unsigned char)(data[len - 1] ^ key[0]);
    if (!disable_xor) iv_len ^= (unsigned char)(data[len - 2] ^ key[1]);
    int body_len = len - 1 - iv_len;
    if (iv_len < iv_min || iv_len > iv_max || body_len < session_header_len + (int)sizeof(u32_t)) {
        mylog(log_debug, "invalid iv length\n");
        return -1;
    }
    char *iv = data + body_len;
    for (int i = 1; i <= iv_len; i++) data[len - 1 - i] ^= key[i & (xor_key_len - 1)];

    xor_header(data, iv, iv_len);
    session_header_t h;
    if (get_session_header(data, body_len, h) != 0) {
        mylog(log_debug, "invalid header\n");
        return -1;
    }
    xor_iv_and_key(data, session_header_len, body_len, iv, iv_len, conn_key_of(h));
    len = body_len;
    if (rm_crc32(data, len) != 0) {
        mylog(log_debug, "rm_crc32 fail\n");
        return -1;
    }
    return 0;
}
int rm_crc32(char *s, int &len) {
    assert(len >= 0);
    len -= sizeof(u32_t);
    if (len < 0) return -1;
    u32_t crc32_in = read_u32(s + len);
    u32_t crc32 = (u32_t)crc32_fast(s, len);
    if (crc32 != crc32_in) return -1;
    return 0;
}
/*
int do_obs()
{

}
int de_obs()*/
int put_conv(u32_t conv, const char *input, int len_in, char *&output, int &len_out) {
    static char buf[buf_len];
    output = buf;
    u32_t n_conv = htonl(conv);
    memcpy(output, &n_conv, sizeof(n_conv));
    memcpy(output + sizeof(n_conv), input, len_in);
    len_out = len_in + (int)(sizeof(n_conv));

    return 0;
}
int get_conv(u32_t &conv, const char *input, int len_in, char *&output, int &len_out) {
    u32_t n_conv;
    memcpy(&n_conv, input, sizeof(n_conv));
    conv = ntohl(n_conv);
    output = (char *)input + sizeof(n_conv);
    len_out = len_in - (int)sizeof(n_conv);
    if (len_out < 0) {
        mylog(log_debug, "len_out<0\n");
        return -1;
    }
    return 0;
}
