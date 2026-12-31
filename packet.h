/*
 * packet.h
 *
 *  Created on: Sep 15, 2017
 *      Author: root
 */

#ifndef PACKET_H_
#define PACKET_H_

#include "common.h"
#include "fd_manager.h"

extern int iv_min;
extern int iv_max;  //< 256;

extern u64_t packet_send_count;
extern u64_t dup_packet_send_count;
extern u64_t packet_recv_count;
extern u64_t dup_packet_recv_count;
extern char key_string[1000];
extern int disable_replay_filter;
extern int random_drop;
extern int disable_xor;

int my_send(const dest_t &dest, char *data, int len);

int add_seq(char *data, int &data_len);
int remove_seq(char *data, int &data_len);

// int sendto_fd_u64 (int fd,u64_t u64,char * buf, int len,int flags);
int sendto_ip_port(u32_t ip, int port, char *buf, int len, int flags);
int send_fd(int fd, char *buf, int len, int flags);

int put_conv(u32_t conv, const char *input, int len_in, char *&output, int &len_out);
int get_conv(u32_t &conv, const char *input, int len_in, char *&output, int &len_out);
int put_crc32(char *s, int &len);
int rm_crc32(char *s, int &len);

// every tunnel packet starts with this header, inside the crc and xor protection:
// type(1) slot(1) session id(8) key number(2) packet number(6)
// see userstory/client-session.md and userstory/key-rotation.md
const int session_header_len = 18;
const int max_slot_num = 16;                        // connections of one client
const u64_t max_packet_number = ((u64_t)1) << 48;   // the number has 6 bytes
const int probe_len = 8;                            // payload of a probe, echoed in the reply

enum pkt_type_t { pkt_c2s_data = 0x01,
                  pkt_c2s_keepalive = 0x02,
                  pkt_c2s_probe = 0x03,
                  pkt_s2c_data = 0x81,          // the server heard from the slot within --confirm-window
                  pkt_s2c_data_unheard = 0x82,  // it did not
                  pkt_s2c_probe_reply = 0x83 };

struct session_header_t {
    unsigned char type;
    unsigned char slot;
    u64_t session_id;
    u16_t key_number;  // selects the key of the connection, see get_conn_key()
    u64_t number;
};
// longest tail added by do_cook(): crc32, iv, iv length. my_send() may add up to 100 bytes, see delay_manager_t::add()
static_assert(session_header_len + 4 + 32 + 1 <= 100, "session header and cook overhead exceed the spare buffer space");

int put_session_header(char *data, int &len, const session_header_t &h);  // moves the data behind the header
int get_session_header(const char *data, int len, session_header_t &h);   // returns -1 if the header is invalid

int do_cook(char *data, int &len);  // the data must start with a session header
int de_cook(char *data, int &len);  // returns -1 if the packet is not valid
#endif /* PACKET_H_ */
