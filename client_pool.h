/*
 * client_pool.h
 *
 * The client's pool of UDP connections to the server, see userstory/connection-pool.md.
 * Every slot holds one connection. When the lifetime of a connection ends or it stops working, a new one with a
 * new source port and destination is tested and takes over the slot, and the old one drains and is closed.
 */

#ifndef CLIENT_POOL_H_
#define CLIENT_POOL_H_

#include "common.h"
#include "connection.h"
#include "packet.h"

enum conn_state_t { conn_testing = 0,
                    conn_in_use,
                    conn_draining };

enum conn_end_reason_t { reason_none = 0,
                         reason_time,
                         reason_failed,
                         reason_end };

struct pool_conn_t : not_copy_able_t {
    conn_state_t state = conn_testing;
    int slot = 0;
    int fd = -1;
    fd64_t fd64 = 0;
    ev_io watcher;
    int dest = 0;  // index into server_addr_list
    int source_port = 0;
    u16_t key_number = 0;  // see get_conn_key()

    u64_t opened = 0;
    u64_t lifetime = 0;                       // ms, 0 means no limit
    conn_end_reason_t replaced = reason_none;  // why the predecessor ended
    u64_t drain_end = 0;
    u64_t last_recv_time = 0;
    u64_t last_send_time = 0;  // of data and keepalives, not of probes

    // the connection is confirmed when the server says that it hears from the slot, or answers a probe.
    // it is only probed if data was sent and no confirmation came for check_wait
    u64_t unconfirmed_since = 0;  // when the first data after the last confirmation was sent, 0 if none was
    u64_t check_wait = 0;         // ms
    u64_t last_confirmed = 0;     // 0 if never

    // probing: up to probe_count probes with the same token, any reply to one of them counts
    int probe_cnt = 0;  // sent in the running check, 0 if none is running
    u64_t probe_time = 0;  // when to send the next probe
    u64_t probe_token = 0;

    // FEC packets, as in stat_t
    u64_t rx_pkt = 0, rx_byte = 0, tx_pkt = 0, tx_byte = 0;
};

struct pool_slot_t {
    pool_conn_t *cur = 0;   // in use
    pool_conn_t *next = 0;  // being tested
    int failed = 0;         // cur stopped working
    u64_t next_attempt = 0;
};

struct client_pool_t : not_copy_able_t {
    u64_t session_id = 0;
    pool_slot_t slots[max_slot_num];
    std::list<pool_conn_t *> draining;
    std::vector<u64_t> avoid_until;  // per destination, 0 if it is not avoided
    u64_t replaced_num[reason_end] = {0};
    u64_t start_wall = 0, start_time = 0;

    void init(struct ev_loop *loop, conn_info_t *conn_info, void (*recv_cb)(struct ev_loop *loop, struct ev_io *watcher, int revents));

    u64_t next_packet_number() {
        return packet_number++;
    }
    // slots to send data on now, returns their number
    int get_send_slots(unsigned char *out);
    // slot for the next packet of a list returned by get_send_slots()
    unsigned char next_slot(const unsigned char *list, int n) {
        return list[send_turn++ % n];
    }
    // counts the packet and returns the socket and key number of the slot's current connection, -1 if there is none
    int get_send_fd(int slot, int len, u16_t &key_number);

    conn_info_t &get_conn_info() {
        return *conn_info;
    }
    void on_data() {  // data was sent or received
        last_data_time = get_current_time();
    }
    void on_confirmed(pool_conn_t *c);
    void on_probe_reply(pool_conn_t *c, u64_t token);
    void tick();
    void report();

   private:
    struct ev_loop *loop = 0;
    conn_info_t *conn_info = 0;
    void (*recv_cb)(struct ev_loop *loop, struct ev_io *watcher, int revents) = 0;
    ev_timer timer;
    u64_t packet_number = 0;
    u16_t next_key_number = 0;  // starts again after 65535, which does no harm
    u64_t idle_time = 0;
    u32_t send_turn = 0;
    u64_t last_data_time = 0;
    int active = 0;
    int replaceable = 1;

    pool_conn_t *open_conn(int slot, conn_end_reason_t replaced, bool exit_on_error);
    void close_conn(pool_conn_t *c);
    int choose_dest(int slot);
    bool all_failed();
    void start_check(pool_conn_t *c, u64_t now);
    int run_check(pool_conn_t *c, u64_t now);  // returns -1 if the check failed
    void send_control(pool_conn_t *c, pkt_type_t type, char *data, int len);
    void send_keepalive(pool_conn_t *c);
    void take_over(pool_slot_t &s, u64_t now);
};

const char *conn_state_str(conn_state_t s);
const char *conn_reason_str(conn_end_reason_t r);

extern client_pool_t client_pool;

#endif /* CLIENT_POOL_H_ */
