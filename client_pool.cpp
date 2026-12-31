/*
 * client_pool.cpp
 *
 * see client_pool.h
 */

#include "client_pool.h"
#include "log.h"
#include "misc.h"

client_pool_t client_pool;

const u64_t idle_time_min = 10 * 1000;         // no data for this long: the tunnel is idle, nothing is probed or replaced
const u64_t keepalive_interval = 5 * 1000;     // on connections that only receive. the server uses a slot for 15 s after hearing from it
const u64_t drain_time = 10 * 1000;
const u64_t avoid_time = 5 * 60 * 1000;        // a destination that failed a test is avoided for this long
const u64_t attempt_interval = 5 * 1000;       // at most one replacement attempt per slot in this time
const double tick_interval = 0.1;              // seconds

static u64_t random_check_wait() {
    return random_between(probe_wait_min * 1000, probe_wait_max * 1000);
}

const char *conn_state_str(conn_state_t s) {
    static const char *str[] = {"testing", "in use", "draining"};
    return str[s];
}
const char *conn_reason_str(conn_end_reason_t r) {
    static const char *str[] = {"-", "time", "failed"};
    return str[r];
}

static void pool_timer_cb(struct ev_loop *loop, struct ev_timer *watcher, int revents) {
    assert(!(revents & EV_ERROR));
    client_pool.tick();
}

void client_pool_t::init(struct ev_loop *loop, conn_info_t *conn_info, void (*recv_cb)(struct ev_loop *loop, struct ev_io *watcher, int revents)) {
    this->loop = loop;
    this->conn_info = conn_info;
    this->recv_cb = recv_cb;
    start_wall = time(0);
    start_time = get_current_time();
    session_id = get_os_random_number_64();
    // a check that is due must be able to finish before the tunnel counts as idle
    idle_time = max(idle_time_min, (u64_t)probe_wait_max * 1000 + (u64_t)probe_count * probe_interval + 500);
    avoid_until.assign(server_addr_list.size(), 0);
    replaceable = !(out_addr && out_addr->get_port() != 0);  // a second socket cannot use the same fixed port

    mylog(log_info, "session id %016llx, %d connections, %d server addresses\n", session_id, pool_size, (int)server_addr_list.size());
    for (int i = 0; i < pool_size; i++) {
        pool_conn_t *c = open_conn(i, reason_none, true);
        if (c == 0) continue;  // logged, tick() tries again
        c->state = conn_in_use;  // used at once, so that the tunnel starts without delay
        // with a single lifetime value all connections would end at the same time again and again
        if (conn_lifetime_min == conn_lifetime_max) c->lifetime = c->lifetime * (i + 1) / pool_size;
        slots[i].cur = c;
    }

    ev_init(&timer, pool_timer_cb);
    ev_timer_set(&timer, tick_interval, tick_interval);
    ev_timer_start(loop, &timer);
}

// a random destination. prefers those that are not avoided, not used by another connection, and not the slot's last one
int client_pool_t::choose_dest(int slot) {
    int n = (int)server_addr_list.size();
    if (n == 1) return 0;

    u64_t now = get_current_time();
    std::vector<char> used(n, 0);
    for (int i = 0; i < pool_size; i++) {
        if (slots[i].cur) used[slots[i].cur->dest] = 1;
        if (slots[i].next) used[slots[i].next->dest] = 1;
    }
    int own = slots[slot].cur ? slots[slot].cur->dest : -1;

    std::vector<int> unused, other, any;
    int oldest = 0;
    for (int i = 0; i < n; i++) {
        if (avoid_until[i] < avoid_until[oldest]) oldest = i;
        if (avoid_until[i] > now) continue;
        any.push_back(i);
        if (i != own) other.push_back(i);
        if (!used[i]) unused.push_back(i);
    }
    std::vector<int> &from = !unused.empty() ? unused : (!other.empty() ? other : any);
    if (from.empty()) return oldest;  // all are avoided: the one that failed longest ago
    return from[get_fake_random_number() % from.size()];
}

pool_conn_t *client_pool_t::open_conn(int slot, conn_end_reason_t replaced, bool exit_on_error) {
    int dest = choose_dest(slot);
    int fd;
    if (new_connected_socket2(fd, server_addr_list[dest], out_addr, out_interface, exit_on_error) != 0) return 0;

    pool_conn_t *c = new pool_conn_t;
    c->slot = slot;
    c->dest = dest;
    c->fd = fd;
    c->fd64 = fd_manager.create(fd);
    c->replaced = replaced;
    c->opened = get_current_time();
    c->key_number = next_key_number++;
    c->check_wait = random_check_wait();
    if (conn_lifetime_max != 0) c->lifetime = random_between(conn_lifetime_min * 1000, conn_lifetime_max * 1000);

    address_t::storage_t local_in = {0};
    socklen_t local_len = sizeof(local_in);
    if (getsockname(fd, (struct sockaddr *)&local_in, &local_len) == 0) {
        address_t local;
        local.from_sockaddr((struct sockaddr *)&local_in, local_len);
        c->source_port = local.get_port();
    }

    ev_io_init(&c->watcher, recv_cb, fd, EV_READ);
    c->watcher.data = c;
    ev_io_start(loop, &c->watcher);
    mylog(log_debug, "slot %d: opened connection from port %d to %s\n", slot, c->source_port, server_addr_list[dest].get_str());
    return c;
}

void client_pool_t::close_conn(pool_conn_t *c) {
    mylog(log_debug, "slot %d: closed connection from port %d\n", c->slot, c->source_port);
    ev_io_stop(loop, &c->watcher);
    fd_manager.fd64_close(c->fd64);
    delete c;
}

int client_pool_t::get_send_slots(unsigned char *out) {
    int n = 0;
    for (int i = 0; i < pool_size; i++) {
        if (slots[i].cur && !slots[i].failed) out[n++] = i;
    }
    if (n != 0) return n;
    for (int i = 0; i < pool_size; i++) {  // all failed: keep trying all of them
        if (slots[i].cur) out[n++] = i;
    }
    return n;
}

int client_pool_t::get_send_fd(int slot, int len, u16_t &key_number) {
    pool_conn_t *c = slots[slot].cur;
    if (c == 0) return -1;
    c->tx_pkt++;
    c->tx_byte += len;
    c->last_send_time = get_current_time();
    if (c->unconfirmed_since == 0) c->unconfirmed_since = c->last_send_time;
    key_number = c->key_number;
    return c->fd;
}

void client_pool_t::send_control(pool_conn_t *c, pkt_type_t type, char *data, int len) {
    dest_t dest;
    dest.type = type_fd64;
    dest.inner.fd64 = c->fd64;
    dest.cook = 1;
    dest.session_id = session_id;
    dest.pkt_type = type;
    dest.slot = c->slot;
    dest.key_number = c->key_number;
    delay_send(0, dest, data, len);
}

void client_pool_t::send_keepalive(pool_conn_t *c) {
    char data[1];  // no payload
    c->last_send_time = get_current_time();
    send_control(c, pkt_c2s_keepalive, data, 0);
}

void client_pool_t::start_check(pool_conn_t *c, u64_t now) {
    c->probe_token = get_fake_random_number_64();
    c->probe_cnt = 0;
    c->probe_time = now;
}

int client_pool_t::run_check(pool_conn_t *c, u64_t now) {
    if (now < c->probe_time) return 0;
    if (c->probe_cnt == probe_count) return -1;
    if (c->probe_cnt == 0) start_check(c, now);
    char data[probe_len];
    write_u64(data, c->probe_token);
    mylog(log_debug, "slot %d: probe %d from port %d\n", c->slot, c->probe_cnt + 1, c->source_port);
    send_control(c, pkt_c2s_probe, data, sizeof(data));
    c->probe_cnt++;
    c->probe_time = now + probe_interval;
    return 0;
}

// the connection works in both directions
void client_pool_t::on_confirmed(pool_conn_t *c) {
    c->last_confirmed = get_current_time();
    c->unconfirmed_since = 0;
    c->check_wait = random_check_wait();
    c->probe_cnt = 0;

    pool_slot_t &s = slots[c->slot];
    if (c == s.cur && s.failed) {
        mylog(log_info, "slot %d: connection from port %d works again\n", c->slot, c->source_port);
        s.failed = 0;
    }
}

void client_pool_t::on_probe_reply(pool_conn_t *c, u64_t token) {
    if (c->probe_cnt == 0 || token != c->probe_token) return;  // late reply of an earlier check
    avoid_until[c->dest] = 0;
    on_confirmed(c);
    pool_slot_t &s = slots[c->slot];
    if (c == s.next) take_over(s, get_current_time());
}

bool client_pool_t::all_failed() {
    for (int i = 0; i < pool_size; i++) {
        if (slots[i].cur && !slots[i].failed) return false;
    }
    return true;
}

// the new connection takes over the slot
void client_pool_t::take_over(pool_slot_t &s, u64_t now) {
    pool_conn_t *c = s.next, *old = s.cur;
    s.next = 0;
    s.cur = c;
    s.failed = 0;
    c->state = conn_in_use;
    char to[max_addr_len];
    server_addr_list[c->dest].to_str(to);
    if (old) {
        old->state = conn_draining;
        old->drain_end = now + drain_time;
        draining.push_back(old);
        replaced_num[c->replaced]++;
        mylog(log_info, "slot %d: replaced connection, reason %s, age %llus: port %d to %s --> port %d to %s\n", c->slot,
              conn_reason_str(c->replaced), (now - old->opened) / 1000, old->source_port, server_addr_list[old->dest].get_str(), c->source_port, to);
    } else {
        mylog(log_info, "slot %d: new connection from port %d to %s\n", c->slot, c->source_port, to);
    }
    send_keepalive(c);  // moves the server's replies to the new connection, even without data
}

void client_pool_t::tick() {
    u64_t now = get_current_time();

    while (!draining.empty() && now >= draining.front()->drain_end) {
        close_conn(draining.front());
        draining.pop_front();
    }

    int now_active = last_data_time != 0 && now - last_data_time < idle_time;
    if (!replaceable) return;
    if (!now_active) {
        if (active) {  // stop running checks and tests, without a result
            for (int i = 0; i < pool_size; i++) {
                if (slots[i].cur) slots[i].cur->probe_cnt = slots[i].cur->unconfirmed_since = 0;
                if (slots[i].next) close_conn(slots[i].next);
                slots[i].next = 0;
            }
        }
        active = 0;
        return;
    }
    active = 1;

    for (int i = 0; i < pool_size; i++) {
        pool_slot_t &s = slots[i];
        bool check = s.cur && !s.failed &&
                     (s.cur->probe_cnt != 0 || (s.cur->unconfirmed_since != 0 && now - s.cur->unconfirmed_since >= s.cur->check_wait));
        if (check && run_check(s.cur, now) != 0) {
            s.failed = 1;  // probe_cnt stays, a late reply still counts
            mylog(log_warn, "slot %d: no answer on connection from port %d to %s, replacing it\n", i, s.cur->source_port, server_addr_list[s.cur->dest].get_str());
            avoid_until[s.cur->dest] = now + avoid_time;
        }
        // needs no answer
        if (s.cur && s.cur->last_recv_time > s.cur->last_send_time && now - s.cur->last_send_time >= keepalive_interval) send_keepalive(s.cur);
        if (s.next && run_check(s.next, now) != 0) {
            mylog(log_info, "slot %d: test of port %d to %s failed\n", i, s.next->source_port, server_addr_list[s.next->dest].get_str());
            avoid_until[s.next->dest] = now + avoid_time;
            close_conn(s.next);
            s.next = 0;
        }
        if (s.next || now < s.next_attempt) continue;

        conn_end_reason_t reason = reason_none;
        if (s.cur && s.failed)
            reason = reason_failed;
        else if (s.cur && s.cur->lifetime != 0 && now >= s.cur->opened + s.cur->lifetime)
            reason = reason_time;
        else if (s.cur)
            continue;
        s.next_attempt = now + attempt_interval;
        s.next = open_conn(i, reason, false);  // on error logged, the old one stays and it is tried again
        if (s.next == 0) continue;
        pool_conn_t *c = s.next;
        // a test needs a server that knows this client. if nothing works, it may not, and only data can change that
        if (all_failed()) take_over(s, now);
        run_check(c, now);
    }
}

void client_pool_t::report() {
    for (int i = 0; i < pool_size; i++) {
        pool_conn_t *c = slots[i].cur;
        if (c == 0) continue;
        mylog(log_info, "[report]slot %d: port %d to %s, client-->server:(fec:%llu pkt;%llu byte)  server-->client:(fec:%llu pkt;%llu byte)\n", i,
              c->source_port, server_addr_list[c->dest].get_str(), c->tx_pkt, c->tx_byte, c->rx_pkt, c->rx_byte);
    }
}
