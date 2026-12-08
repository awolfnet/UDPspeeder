/*
 * mgmt.cpp
 *
 * Local management endpoint for speederctl.
 *
 * Protocol: one request per connection. The client sends one line,
 *   <text|json> <command> [<args>...]\n
 * the server replies with a first line "OK" or "ERR <message>", then the body, and closes.
 *
 * Everything runs inside the main libev loop; all socket I/O is non-blocking.
 */

#include "mgmt.h"
#include "common.h"
#include "log.h"
#include "connection.h"
#include "misc.h"

char mgmt_sock_file[mgmt_sock_path_max + 1] = "";

#if defined(__linux__)

#include <sys/un.h>
#include <sys/stat.h>
#include <algorithm>

static_assert(sizeof(((sockaddr_un *)0)->sun_path) == mgmt_sock_path_max + 1, "unexpected sun_path size");

static const int mgmt_max_request_len = 1024;  // including the trailing \n
static const int mgmt_max_conns = 8;
static const double mgmt_conn_timeout = 2.0;  // seconds to send a full request (and again to read the reply)

struct mgmt_conn_t {
    ev_io io;
    ev_timer timer;
    int fd;
    std::string in;
    std::string out;
    size_t out_pos;
};

static struct ev_loop *mgmt_loop = 0;
static ev_io mgmt_listen_watcher;
static int mgmt_listen_fd = -1;
static int mgmt_sock_created = 0;
static int mgmt_conn_num = 0;

//------------------------------------------------------------------------------
// formatting helpers

static std::string str_printf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static std::string str_printf(const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    return buf;
}

static std::string addr_to_string(const address_t &addr) {
    char buf[max_addr_len + 20];
    address_t tmp = addr;  // to_str() is not const
    tmp.to_str(buf);
    return buf;
}

static std::string fmt_duration(u64_t ms) {
    u64_t s = ms / 1000;
    if (ms < 10000) return str_printf("%.1fs", ms / 1000.0);
    if (s < 60) return str_printf("%llus", (unsigned long long)s);
    if (s < 3600) return str_printf("%llum%02llus", (unsigned long long)(s / 60), (unsigned long long)(s % 60));
    if (s < 86400) return str_printf("%lluh%02llum", (unsigned long long)(s / 3600), (unsigned long long)(s % 3600 / 60));
    return str_printf("%llud%02lluh", (unsigned long long)(s / 86400), (unsigned long long)(s % 86400 / 3600));
}

static std::string fmt_bytes(u64_t n) {
    static const char units[] = "KMGTPE";
    if (n < 1024) return str_printf("%lluB", (unsigned long long)n);
    double v = (double)n;
    int i = -1;
    while (v >= 1024 && i < 5) {
        v /= 1024;
        i++;
    }
    if (v < 10) return str_printf("%.1f%c", v, units[i]);
    return str_printf("%.0f%c", v, units[i]);
}

static std::string json_str(const std::string &s) {
    std::string r = "\"";
    for (size_t i = 0; i < s.size(); i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '"') r += "\\\"";
        else if (c == '\\') r += "\\\\";
        else if (c < 0x20) r += str_printf("\\u%04x", c);
        else r += (char)c;
    }
    r += "\"";
    return r;
}

static std::string json_u64(u64_t v) {
    return str_printf("%llu", (unsigned long long)v);
}

// left-aligned table, two spaces between columns, no padding after the last column
static std::string fmt_table(const vector<vector<string> > &rows) {
    vector<size_t> width;
    for (size_t r = 0; r < rows.size(); r++) {
        for (size_t c = 0; c < rows[r].size(); c++) {
            if (width.size() <= c) width.push_back(0);
            width[c] = std::max(width[c], rows[r][c].size());
        }
    }
    std::string out;
    for (size_t r = 0; r < rows.size(); r++) {
        for (size_t c = 0; c < rows[r].size(); c++) {
            out += rows[r][c];
            if (c + 1 < rows[r].size()) out += std::string(width[c] - rows[r][c].size() + 2, ' ');
        }
        out += "\n";
    }
    return out;
}

//------------------------------------------------------------------------------
// client data

struct client_info_t {
    std::string addr;
    std::string listen;
    u64_t first_seen_ms;
    u64_t recv_idle_ms;
    u64_t idle_ms;
    u64_t sessions;
    // RX: from the client. pkt/byte = original packets after FEC decoding, fec_* = packets on the wire.
    u64_t rx_pkt, rx_byte, rx_fec_pkt, rx_fec_byte;
    // TX: to the client. pkt/byte = original packets before FEC encoding, fec_* = packets on the wire.
    u64_t tx_pkt, tx_byte, tx_fec_pkt, tx_fec_byte;
};

static u64_t elapsed(u64_t now, u64_t t) {
    return now > t ? now - t : 0;
}

static client_info_t get_client_info(const address_t &addr, conn_info_t &c, u64_t now) {
    client_info_t i;
    i.addr = addr_to_string(addr);
    i.listen = addr_to_string(c.local_listen_addr);
    i.first_seen_ms = elapsed(now, c.first_seen_time);
    i.recv_idle_ms = elapsed(now, c.last_recv_time);
    i.idle_ms = elapsed(now, c.last_active_time);
    i.sessions = c.conv_manager.s.get_size();

    const inner_stat_t &rx = c.stat.fec_to_normal;
    i.rx_pkt = rx.output_packet_num;
    i.rx_byte = rx.output_packet_size;
    i.rx_fec_pkt = rx.input_packet_num;
    i.rx_fec_byte = rx.input_packet_size;

    const inner_stat_t &tx = c.stat.normal_to_fec;
    i.tx_pkt = tx.input_packet_num;
    i.tx_byte = tx.input_packet_size;
    i.tx_fec_pkt = tx.output_packet_num;
    i.tx_fec_byte = tx.output_packet_size;
    return i;
}

static std::string client_json(const client_info_t &i) {
    std::string r = "{";
    r += "\"addr\":" + json_str(i.addr);
    r += ",\"listen\":" + json_str(i.listen);
    r += ",\"first_seen_ms\":" + json_u64(i.first_seen_ms);
    r += ",\"recv_idle_ms\":" + json_u64(i.recv_idle_ms);
    r += ",\"idle_ms\":" + json_u64(i.idle_ms);
    r += ",\"sessions\":" + json_u64(i.sessions);
    r += ",\"rx\":{\"pkt\":" + json_u64(i.rx_pkt) + ",\"byte\":" + json_u64(i.rx_byte) +
         ",\"fec_pkt\":" + json_u64(i.rx_fec_pkt) + ",\"fec_byte\":" + json_u64(i.rx_fec_byte) + "}";
    r += ",\"tx\":{\"pkt\":" + json_u64(i.tx_pkt) + ",\"byte\":" + json_u64(i.tx_byte) +
         ",\"fec_pkt\":" + json_u64(i.tx_fec_pkt) + ",\"fec_byte\":" + json_u64(i.tx_fec_byte) + "}";
    r += "}";
    return r;
}

static std::string client_show_text(const client_info_t &i) {
    vector<vector<string> > rows;
    rows.push_back({"address", i.addr});
    rows.push_back({"listen", i.listen});
    rows.push_back({"first seen", fmt_duration(i.first_seen_ms)});
    rows.push_back({"last recv", fmt_duration(i.recv_idle_ms)});
    rows.push_back({"last activity", fmt_duration(i.idle_ms) + "   (either direction; used by the idle timeout)"});
    rows.push_back({"sessions", json_u64(i.sessions)});
    rows.push_back({"rx", str_printf("original %llu pkt / %s    fec %llu pkt / %s",
                                     (unsigned long long)i.rx_pkt, fmt_bytes(i.rx_byte).c_str(),
                                     (unsigned long long)i.rx_fec_pkt, fmt_bytes(i.rx_fec_byte).c_str())});
    rows.push_back({"tx", str_printf("original %llu pkt / %s    fec %llu pkt / %s",
                                     (unsigned long long)i.tx_pkt, fmt_bytes(i.tx_byte).c_str(),
                                     (unsigned long long)i.tx_fec_pkt, fmt_bytes(i.tx_fec_byte).c_str())});
    return fmt_table(rows);
}

// clients are looked up by the exact string address_t::to_str() prints.
// address_t::from_str() is not used on request data because it exits the process on bad input.
static unordered_map<address_t, conn_info_t *>::iterator find_client(const std::string &s) {
    unordered_map<address_t, conn_info_t *>::iterator it;
    for (it = conn_manager.mp.begin(); it != conn_manager.mp.end(); it++) {
        if (addr_to_string(it->first) == s) return it;
    }
    return conn_manager.mp.end();
}

//------------------------------------------------------------------------------
// commands. Each returns the full reply: "OK\n" + body, or "ERR <message>\n".

static std::string reply_ok(const std::string &body) {
    return "OK\n" + body;
}

static std::string reply_err(const std::string &msg) {
    return "ERR " + msg + "\n";
}

static std::string cmd_client_list(bool json) {
    u64_t now = get_current_time();
    vector<client_info_t> clients;
    for (auto it = conn_manager.mp.begin(); it != conn_manager.mp.end(); it++) {
        clients.push_back(get_client_info(it->first, *it->second, now));
    }

    if (json) {
        std::string r = "{\"clients\":[";
        for (size_t k = 0; k < clients.size(); k++) {
            if (k) r += ",";
            r += client_json(clients[k]);
        }
        r += "],\"count\":" + json_u64(clients.size()) + ",\"max\":" + json_u64(max_conn_num) + "}\n";
        return reply_ok(r);
    }

    vector<vector<string> > rows;
    rows.push_back({"ADDRESS", "LISTEN", "FIRST SEEN", "LAST RECV", "SESSIONS", "RX PKT", "RX BYTES", "TX PKT", "TX BYTES"});
    for (size_t k = 0; k < clients.size(); k++) {
        const client_info_t &i = clients[k];
        rows.push_back({i.addr, i.listen, fmt_duration(i.first_seen_ms), fmt_duration(i.recv_idle_ms), json_u64(i.sessions),
                        json_u64(i.rx_pkt), fmt_bytes(i.rx_byte), json_u64(i.tx_pkt), fmt_bytes(i.tx_byte)});
    }
    std::string r = fmt_table(rows);
    r += str_printf("%d client%s (max %d)\n", (int)clients.size(), clients.size() == 1 ? "" : "s", max_conn_num);
    return reply_ok(r);
}

static std::string cmd_client_show(bool json, const std::string &addr_str) {
    auto it = find_client(addr_str);
    if (it == conn_manager.mp.end()) return reply_err("no such client: " + addr_str);
    client_info_t i = get_client_info(it->first, *it->second, get_current_time());
    if (json) return reply_ok(client_json(i) + "\n");
    return reply_ok(client_show_text(i));
}

static std::string cmd_client_kill(bool json, const std::string &addr_str) {
    auto it = find_client(addr_str);
    if (it == conn_manager.mp.end()) return reply_err("no such client: " + addr_str);
    address_t addr = it->first;
    client_info_t i = get_client_info(addr, *it->second, get_current_time());

    conn_manager.kill(addr);

    mylog(log_info, "client %s killed by mgmt, rx pkt=%llu byte=%llu, tx pkt=%llu byte=%llu\n", i.addr.c_str(),
          (unsigned long long)i.rx_pkt, (unsigned long long)i.rx_byte, (unsigned long long)i.tx_pkt, (unsigned long long)i.tx_byte);

    if (json) return reply_ok(client_json(i) + "\n");
    return reply_ok("killed " + i.addr + "\n");
}

static std::string handle_request(std::string line) {
    if (!line.empty() && line[line.size() - 1] == '\r') line.erase(line.size() - 1);
    vector<string> v = string_to_vec(line.c_str(), " \t");
    if (v.empty()) return reply_err("empty request");

    bool json;
    if (v[0] == "text") json = false;
    else if (v[0] == "json") json = true;
    else return reply_err("unknown format '" + v[0] + "', expected text or json");

    if (v.size() < 2) return reply_err("missing command");
    const std::string &cmd = v[1];

    if (cmd == "ping") {
        if (v.size() != 2) return reply_err("usage: ping");
        return reply_ok(json ? "{}\n" : "");
    }

    if (cmd == "client") {
        const char *usage = "usage: client list | client show <addr> | client kill <addr>";
        if (program_mode != server_mode) return reply_err("client commands are only available in server mode");
        if (v.size() < 3) return reply_err(usage);
        const std::string &sub = v[2];
        if (sub == "list") {
            if (v.size() != 3) return reply_err(usage);
            return cmd_client_list(json);
        }
        if (sub == "show" || sub == "kill") {
            if (v.size() != 4) return reply_err(usage);
            return sub == "show" ? cmd_client_show(json, v[3]) : cmd_client_kill(json, v[3]);
        }
        return reply_err("unknown command: client " + sub);
    }

    return reply_err("unknown command: " + cmd);
}

//------------------------------------------------------------------------------
// connections

static void mgmt_conn_close(mgmt_conn_t *c) {
    ev_io_stop(mgmt_loop, &c->io);
    ev_timer_stop(mgmt_loop, &c->timer);
    close(c->fd);
    delete c;
    mgmt_conn_num--;
}

static void mgmt_write_cb(struct ev_loop *loop, struct ev_io *watcher, int revents) {
    mgmt_conn_t *c = (mgmt_conn_t *)watcher->data;
    while (c->out_pos < c->out.size()) {
        ssize_t n = send(c->fd, c->out.data() + c->out_pos, c->out.size() - c->out_pos, MSG_NOSIGNAL);
        if (n > 0) {
            c->out_pos += n;
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;  // wait for EV_WRITE
        mylog(log_debug, "mgmt: send failed: %s\n", strerror(errno));
        break;
    }
    mgmt_conn_close(c);
}

static void mgmt_start_reply(mgmt_conn_t *c, const std::string &reply) {
    c->out = reply;
    c->out_pos = 0;
    ev_io_stop(mgmt_loop, &c->io);
    ev_io_init(&c->io, mgmt_write_cb, c->fd, EV_WRITE);
    c->io.data = c;
    ev_io_start(mgmt_loop, &c->io);
    ev_timer_stop(mgmt_loop, &c->timer);  // give the reader a fresh deadline
    ev_timer_set(&c->timer, mgmt_conn_timeout, 0);
    ev_timer_start(mgmt_loop, &c->timer);
    mgmt_write_cb(mgmt_loop, &c->io, EV_WRITE);  // try at once; usually finishes here
}

static void mgmt_read_cb(struct ev_loop *loop, struct ev_io *watcher, int revents) {
    mgmt_conn_t *c = (mgmt_conn_t *)watcher->data;
    char buf[mgmt_max_request_len + 1];
    ssize_t n = recv(c->fd, buf, sizeof(buf), 0);
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return;
    if (n <= 0) {  // EOF before a full line, or an error: close without a reply
        mgmt_conn_close(c);
        return;
    }
    c->in.append(buf, n);

    size_t pos = c->in.find('\n');
    if (pos == std::string::npos) {
        if ((int)c->in.size() >= mgmt_max_request_len) mgmt_start_reply(c, reply_err("request too long"));
        return;
    }
    if ((int)pos + 1 > mgmt_max_request_len) {
        mgmt_start_reply(c, reply_err("request too long"));
        return;
    }
    std::string line = c->in.substr(0, pos);
    mylog(log_debug, "mgmt: request [%s]\n", line.c_str());
    mgmt_start_reply(c, handle_request(line));
}

static void mgmt_timer_cb(struct ev_loop *loop, struct ev_timer *watcher, int revents) {
    mgmt_conn_t *c = (mgmt_conn_t *)watcher->data;
    mylog(log_debug, "mgmt: connection timed out\n");
    mgmt_conn_close(c);
}

static void mgmt_accept_cb(struct ev_loop *loop, struct ev_io *watcher, int revents) {
    for (;;) {
        int fd = accept4(mgmt_listen_fd, 0, 0, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (fd < 0) {
            if (errno == EINTR) continue;
            if (errno != EAGAIN && errno != EWOULDBLOCK) mylog(log_warn, "mgmt: accept failed: %s\n", strerror(errno));
            return;
        }
        if (mgmt_conn_num >= mgmt_max_conns) {
            const char *busy = "ERR busy\n";
            send(fd, busy, strlen(busy), MSG_NOSIGNAL | MSG_DONTWAIT);
            close(fd);
            continue;
        }
        mgmt_conn_t *c = new mgmt_conn_t;
        c->fd = fd;
        c->out_pos = 0;
        mgmt_conn_num++;

        ev_io_init(&c->io, mgmt_read_cb, fd, EV_READ);
        c->io.data = c;
        ev_io_start(mgmt_loop, &c->io);

        ev_timer_init(&c->timer, mgmt_timer_cb, mgmt_conn_timeout, 0);
        c->timer.data = c;
        ev_timer_start(mgmt_loop, &c->timer);
    }
}

//------------------------------------------------------------------------------
// setup and cleanup

static void mgmt_fatal_errno(const char *what) {
    mylog(log_fatal, "management socket %s: %s failed: %s\n", mgmt_sock_file, what, strerror(errno));
    myexit(-1);
}

// returns only if the path is free to use (it did not exist, or it was a stale socket and was removed)
static void mgmt_check_existing_path(const struct sockaddr_un &sa) {
    struct stat st;
    if (lstat(mgmt_sock_file, &st) != 0) {
        if (errno == ENOENT) return;
        mgmt_fatal_errno("stat");
    }
    if (!S_ISSOCK(st.st_mode)) {
        mylog(log_fatal, "management socket %s: the path exists and is not a socket\n", mgmt_sock_file);
        myexit(-1);
    }
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) mgmt_fatal_errno("socket");
    int ret = connect(fd, (const struct sockaddr *)&sa, sizeof(sa));
    int err = errno;
    close(fd);
    if (ret == 0) {
        mylog(log_fatal, "management socket %s is in use by another running instance\n", mgmt_sock_file);
        myexit(-1);
    }
    if (err != ECONNREFUSED) {
        errno = err;
        mgmt_fatal_errno("connect to existing socket");
    }
    if (unlink(mgmt_sock_file) != 0) mgmt_fatal_errno("unlink stale socket");
    mylog(log_warn, "removed stale management socket %s\n", mgmt_sock_file);
}

void mgmt_init(struct ev_loop *loop) {
    if (mgmt_sock_file[0] == 0) return;
    mgmt_loop = loop;

    struct sockaddr_un sa;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    if (strlen(mgmt_sock_file) > sizeof(sa.sun_path) - 1) {
        mylog(log_fatal, "management socket path is too long (max %d bytes)\n", (int)sizeof(sa.sun_path) - 1);
        myexit(-1);
    }
    strcpy(sa.sun_path, mgmt_sock_file);

    mgmt_check_existing_path(sa);

    mgmt_listen_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (mgmt_listen_fd < 0) mgmt_fatal_errno("socket");

    mode_t old_umask = umask(0177);  // create the socket as 0600, with no window of wider permissions
    int ret = bind(mgmt_listen_fd, (const struct sockaddr *)&sa, sizeof(sa));
    int err = errno;
    umask(old_umask);
    if (ret != 0) {
        errno = err;
        mgmt_fatal_errno("bind");
    }
    mgmt_sock_created = 1;  // from here on, mgmt_cleanup() removes the file

    if (listen(mgmt_listen_fd, 16) != 0) mgmt_fatal_errno("listen");

    ev_io_init(&mgmt_listen_watcher, mgmt_accept_cb, mgmt_listen_fd, EV_READ);
    ev_io_start(loop, &mgmt_listen_watcher);

    mylog(log_info, "management socket at %s\n", mgmt_sock_file);
}

void mgmt_cleanup() {
    if (!mgmt_sock_created) return;
    mgmt_sock_created = 0;
    unlink(mgmt_sock_file);
}

#else  // not Linux: the option is rejected in misc.cpp, so these are never active

void mgmt_init(struct ev_loop *loop) {
}

void mgmt_cleanup() {
}

#endif
