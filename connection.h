/*
 * connection.h
 *
 *  Created on: Sep 23, 2017
 *      Author: root
 */

#ifndef CONNECTION_H_
#define CONNECTION_H_

extern int disable_anti_replay;

#include "connection.h"
#include "common.h"
#include "log.h"
#include "delay_manager.h"
#include "fd_manager.h"
#include "fec_manager.h"
#include "packet.h"

extern int report_interval;
extern int confirm_window;  // server only: --confirm-window in seconds

const int disable_conv_clear = 0;

void server_clear_function(u64_t u64);

template <class T>
struct conv_manager_t  // manage the udp connections
{
    // typedef hash_map map;
    unordered_map<T, u32_t> data_to_conv;  // conv and u64 are both supposed to be uniq
    unordered_map<u32_t, T> conv_to_data;

    lru_collector_t<u32_t> lru;
    // unordered_map<u32_t,u64_t> conv_last_active_time;

    // unordered_map<u32_t,u64_t>::iterator clear_it;

    void (*additional_clear_function)(T data) = 0;

    long long last_clear_time;

    conv_manager_t() {
        // clear_it=conv_last_active_time.begin();
        long long last_clear_time = 0;
        additional_clear_function = 0;
    }
    ~conv_manager_t() {
        clear();
    }
    int get_size() {
        return conv_to_data.size();
    }
    void reserve() {
        data_to_conv.reserve(10007);
        conv_to_data.reserve(10007);
        // conv_last_active_time.reserve(10007);

        lru.mp.reserve(10007);
    }
    void clear() {
        if (disable_conv_clear) return;

        if (additional_clear_function != 0) {
            for (auto it = conv_to_data.begin(); it != conv_to_data.end(); it++) {
                // int fd=int((it->second<<32u)>>32u);
                additional_clear_function(it->second);
            }
        }
        data_to_conv.clear();
        conv_to_data.clear();

        lru.clear();
        // conv_last_active_time.clear();

        // clear_it=conv_last_active_time.begin();
    }
    u32_t get_new_conv() {
        u32_t conv = get_fake_random_number_nz();
        while (conv_to_data.find(conv) != conv_to_data.end()) {
            conv = get_fake_random_number_nz();
        }
        return conv;
    }
    int is_conv_used(u32_t conv) {
        return conv_to_data.find(conv) != conv_to_data.end();
    }
    int is_data_used(T data) {
        return data_to_conv.find(data) != data_to_conv.end();
    }
    u32_t find_conv_by_data(T data) {
        return data_to_conv[data];
    }
    T find_data_by_conv(u32_t conv) {
        return conv_to_data[conv];
    }
    int update_active_time(u32_t conv) {
        // return conv_last_active_time[conv]=get_current_time();
        lru.update(conv);
        return 0;
    }
    int insert_conv(u32_t conv, T data) {
        data_to_conv[data] = conv;
        conv_to_data[conv] = data;
        // conv_last_active_time[conv]=get_current_time();
        lru.new_key(conv);
        return 0;
    }
    int erase_conv(u32_t conv) {
        if (disable_conv_clear) return 0;
        T data = conv_to_data[conv];
        if (additional_clear_function != 0) {
            additional_clear_function(data);
        }
        conv_to_data.erase(conv);
        data_to_conv.erase(data);
        // conv_last_active_time.erase(conv);
        lru.erase(conv);
        return 0;
    }
    int clear_inactive(char *info = 0) {
        if (get_current_time() - last_clear_time > conv_clear_interval) {
            last_clear_time = get_current_time();
            return clear_inactive0(info);
        }
        return 0;
    }
    int clear_inactive0(char *info) {
        if (disable_conv_clear) return 0;

        unordered_map<u32_t, u64_t>::iterator it;
        unordered_map<u32_t, u64_t>::iterator old_it;

        // map<uint32_t,uint64_t>::iterator it;
        int cnt = 0;
        // it=clear_it;
        int size = lru.size();
        int num_to_clean = size / conv_clear_ratio + conv_clear_min;  // clear 1/10 each time,to avoid latency glitch

        num_to_clean = min(num_to_clean, size);

        my_time_t current_time = get_current_time();
        for (;;) {
            if (cnt >= num_to_clean) break;
            if (lru.empty()) break;

            u32_t conv;
            my_time_t ts = lru.peek_back(conv);

            if (current_time - ts < conv_timeout) break;

            erase_conv(conv);
            if (info == 0) {
                mylog(log_info, "conv %x cleared\n", conv);
            } else {
                mylog(log_info, "[%s]conv %x cleared\n", info, conv);
            }
            cnt++;
        }
        return 0;
    }

    /*
conv_manager_t();
~conv_manager_t();
int get_size();
void reserve();
void clear();
u32_t get_new_conv();
int is_conv_used(u32_t conv);
int is_u64_used(T u64);
u32_t find_conv_by_u64(T u64);
T find_u64_by_conv(u32_t conv);
int update_active_time(u32_t conv);
int insert_conv(u32_t conv,T u64);
int erase_conv(u32_t conv);
int clear_inactive(char * ip_port=0);
int clear_inactive0(char * ip_port);*/
};  // g_conv_manager;

struct inner_stat_t {
    u64_t input_packet_num;
    u64_t input_packet_size;
    u64_t output_packet_num;
    u64_t output_packet_size;
};
struct stat_t {
    u64_t last_report_time;
    inner_stat_t normal_to_fec;
    inner_stat_t fec_to_normal;
    stat_t() {
        clear();
    }
    void clear(){
        memset(this, 0, sizeof(stat_t));
    }
    int report_as_client() {  // returns 1 if it reported
        if (report_interval != 0 && get_current_time() - last_report_time > u64_t(report_interval) * 1000) {
            last_report_time = get_current_time();
            inner_stat_t &a = normal_to_fec;
            inner_stat_t &b = fec_to_normal;
            mylog(log_info, "[report]client-->server:(original:%llu pkt;%llu byte) (fec:%llu pkt,%llu byte)  server-->client:(original:%llu pkt;%llu byte) (fec:%llu pkt;%llu byte)\n",
                  a.input_packet_num, a.input_packet_size, a.output_packet_num, a.output_packet_size,
                  b.output_packet_num, b.output_packet_size, b.input_packet_num, b.input_packet_size);
            return 1;
        }
        return 0;
    }
    void report_as_server(address_t &addr) {
        if (report_interval != 0 && get_current_time() - last_report_time > u64_t(report_interval) * 1000) {
            last_report_time = get_current_time();
            inner_stat_t &a = fec_to_normal;
            inner_stat_t &b = normal_to_fec;
            mylog(log_info, "[report][%s]client-->server:(original:%llu pkt;%llu byte) (fec:%llu pkt;%llu byte)  server-->client:(original:%llu pkt;%llu byte) (fec:%llu pkt;%llu byte)\n",
                  addr.get_str(),
                  a.output_packet_num, a.output_packet_size, a.input_packet_num, a.input_packet_size,
                  b.input_packet_num, b.input_packet_size, b.output_packet_num, b.output_packet_size);
        }
    }
};

// counters of one server listen socket, from process start. see userstory/server-status-query.md
struct listen_stat_t {
    inner_stat_t fec_to_normal;  // RX: input = FEC packets, output = original packets
    inner_stat_t normal_to_fec;  // TX: input = original packets, output = FEC packets
    u64_t drop_oversize;         // dropped by local_listen_cb, by reason
    u64_t drop_invalid;
    u64_t drop_conn_limit;
    u64_t drop_replay;           // packet number already received or too old
    u64_t drop_unknown_session;  // probe or keepalive of a session the server does not know
    u64_t drop_killed;           // of a connection ended with speederctl conns kill
    fec_drop_stat_t fec_drop;  // discarded by the FEC decoder, by reason
    listen_stat_t() {
        memset(this, 0, sizeof(*this));
    }
};

// sliding window over the packet numbers of one session. see userstory/client-session.md
const u32_t replay_window_size = 8192;
struct replay_window_t {
    u64_t highest;
    int used;
    u64_t bitmap[replay_window_size / 64];
    replay_window_t() {
        memset(this, 0, sizeof(*this));
    }
    // returns 1 and remembers the number if it is new, 0 if it was already received or is too old
    int accept(u64_t number) {
        if (!used) {
            used = 1;
            highest = number;
        } else if (number > highest) {
            if (number - highest >= replay_window_size) {
                memset(bitmap, 0, sizeof(bitmap));
            } else {
                for (u64_t n = highest + 1; n < number; n++) clear_bit(n);
            }
            highest = number;
        } else {
            if (highest - number >= replay_window_size) return 0;
            if (bitmap[number % replay_window_size / 64] >> (number % 64) & 1) return 0;
        }
        bitmap[number % replay_window_size / 64] |= (u64_t)1 << (number % 64);
        return 1;
    }

   private:
    void clear_bit(u64_t n) {
        bitmap[n % replay_window_size / 64] &= ~((u64_t)1 << (n % 64));
    }
};

const u64_t slot_fresh_time = 15 * 1000;  // the server sends on slots it heard from within this time

const u64_t killed_conn_time = 60 * 1000;  // a killed connection works again after this time, if it was not replaced

// server only: one connection slot of a client
struct server_slot_t {
    int known = 0;
    address_t addr;         // current source address of the client's connection
    int listen_fd = -1;     // listen socket its packets arrive on
    address_t listen_addr;
    listen_stat_t *listen_stat = 0;
    u16_t key_number = 0;   // of the client's connection, used for replies
    u64_t highest_number = 0;  // of data and keepalive packets; a higher one moves the address
    u64_t addr_since = 0;
    u64_t last_recv_time = 0;
    // FEC packets, as in stat_t
    u64_t rx_pkt = 0, rx_byte = 0, tx_pkt = 0, tx_byte = 0;

    // a connection ended with speederctl conns kill. its packets are dropped until the client has replaced it
    int killed = 0;
    u16_t killed_key_number = 0;
    u64_t killed_until = 0;  // set when the first packet is dropped
    void kill() {
        killed = 1;
        killed_key_number = key_number;
        killed_until = 0;
        known = 0;
    }
    bool is_killed(u16_t number);

    bool heard_recently() const {  // within --confirm-window
        return get_current_time() - last_recv_time < (u64_t)confirm_window * 1000;
    }
};

struct conn_info_t : not_copy_able_t  // stores info for a raw connection.for client ,there is only one connection,for server there can be thousand of connection since server can
// handle multiple clients
{
    union tmp_union_t {
        conv_manager_t<address_t> c;
        conv_manager_t<u64_t> s;
        // avoid templates here and there, avoid pointer and type cast
        tmp_union_t() {
            if (program_mode == client_mode) {
                new (&c) conv_manager_t<address_t>();
            } else {
                assert(program_mode == server_mode);
                new (&s) conv_manager_t<u64_t>();
            }
        }
        ~tmp_union_t() {
            if (program_mode == client_mode) {
                c.~conv_manager_t<address_t>();
            } else {
                assert(program_mode == server_mode);
                s.~conv_manager_t<u64_t>();
            }
        }
    } conv_manager;

    fec_encode_manager_t fec_encode_manager;
    fec_decode_manager_t fec_decode_manager;
    ev_timer timer;
    // my_timer_t timer;

    u64_t last_active_time;  // refreshed by packets in either direction; used by the idle timeout
    u64_t last_recv_time = 0;   // refreshed only by packets received from the client (server only)
    u64_t first_seen_time = 0;  // server only
    stat_t stat;

    struct ev_loop *loop = 0;
    int local_listen_fd;
    address_t local_listen_addr;  // server only: the listen address this client's packets arrive on
    listen_stat_t *listen_stat = 0;  // server only: counters of the current listen socket, set with local_listen_fd

    // the rest is only used for server
    u64_t session_id = 0;
    address_t addr;  // source address of the most recent data or keepalive packet
    u64_t highest_number = 0;
    u64_t next_packet_number = 0;
    u64_t addr_changes = 0;  // over all slots
    replay_window_t replay_window;
    server_slot_t slots[max_slot_num];
    u32_t send_turn = 0;

    // slots to send on now, returns their number. falls back to the slot heard from last
    int get_send_slots(unsigned char *out);
    // counts the packet and returns the socket, address and key number to send it with
    int get_send_fd(int slot, int len, address_t *&to, u16_t &key_number);

    conn_info_t() {
        if (program_mode == server_mode) {
            conv_manager.s.additional_clear_function = server_clear_function;
        } else {
            assert(program_mode == client_mode);
        }
    }

    ~conn_info_t() {
        if (loop)
            ev_timer_stop(loop, &timer);
    }
    void update_active_time() {
        last_active_time = get_current_time();
    }
    /*
    conn_info_t(const conn_info_t &b)
    {
            assert(0==1);
    }*/
};
/*
struct conn_manager_t  //manager for connections. for client,we dont need conn_manager since there is only one connection.for server we use one conn_manager for all connections
{

        unordered_map<u64_t,conn_info_t*> mp;//<ip,port> to conn_info_t;
        unordered_map<u64_t,conn_info_t*>::iterator clear_it;
        long long last_clear_time;

        conn_manager_t();
        conn_manager_t(const conn_info_t &b)
        {
                assert(0==1);
        }
        int exist(ip_port_t);
        conn_info_t *& find_p(ip_port_t);  //be aware,the address may change after rehash
        conn_info_t & find(ip_port_t) ; //be aware,the address may change after rehash
        int insert(ip_port_t);

        int erase(unordered_map<u64_t,conn_info_t*>::iterator erase_it);
        int clear_inactive();
        int clear_inactive0();

};*/

struct conn_manager_t  // manager for connections. for client,we dont need conn_manager since there is only one connection.for server we use one conn_manager for all connections
{
    unordered_map<u64_t, conn_info_t *> mp;  // key: session id. put it at end so that it de-constructs first
    unordered_map<u64_t, conn_info_t *>::iterator clear_it;

    long long last_clear_time;

    conn_manager_t();
    conn_info_t *find(u64_t session_id);  // null if there is none
    conn_info_t &insert(u64_t session_id);

    int erase(unordered_map<u64_t, conn_info_t *>::iterator erase_it);
    int kill(u64_t session_id);  // remove a client at once, even if it still has sessions
    int clear_inactive();
    int clear_inactive0();
};

extern conn_manager_t conn_manager;

#endif /* CONNECTION_H_ */
