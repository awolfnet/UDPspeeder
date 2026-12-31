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

#include <set>
#include "mgmt.h"
#include "common.h"
#include "log.h"
#include "connection.h"
#include "misc.h"
#include "client_pool.h"
#include "tunnel.h"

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

// one connection slot of a client
struct client_slot_info_t {
    int slot;
    std::string addr, listen;
    bool stale;
    bool reports_ok;  // data to the client says that the server hears from the slot
    int key_number;
    u64_t age_ms, recv_idle_ms;
    u64_t rx_fec_pkt, rx_fec_byte, tx_fec_pkt, tx_fec_byte;
};

static std::string id_to_string(u64_t id) {
    return str_printf("%016llx", (unsigned long long)id);
}

struct client_info_t {
    std::string addr;
    std::string ips;  // for the list: without port, because every connection has another one
    std::string listen;
    u64_t first_seen_ms;
    u64_t recv_idle_ms;
    u64_t idle_ms;
    u64_t sessions;
    // RX: from the client. pkt/byte = original packets after FEC decoding, fec_* = packets on the wire.
    u64_t rx_pkt, rx_byte, rx_fec_pkt, rx_fec_byte;
    // TX: to the client. pkt/byte = original packets before FEC encoding, fec_* = packets on the wire.
    u64_t tx_pkt, tx_byte, tx_fec_pkt, tx_fec_byte;
    std::string id;
    u64_t addr_changes;
    int conns_in_use, conns;
    vector<client_slot_info_t> slots;
};

static const char *slot_state_str(const client_slot_info_t &s) {
    return s.stale ? "stale" : "in use";
}

static const char *reports_str(const client_slot_info_t &s) {
    return s.reports_ok ? "ok" : "no recv";
}

static u64_t elapsed(u64_t now, u64_t t) {
    return now > t ? now - t : 0;
}

// "1.2.3.4:5" --> "1.2.3.4", "[::1]:5" --> "::1"
static std::string ip_of(const std::string &addr) {
    std::string ip = addr.substr(0, addr.rfind(':'));
    if (!ip.empty() && ip[0] == '[') ip = ip.substr(1, ip.size() - 2);
    return ip;
}

static client_info_t get_client_info(conn_info_t &c, u64_t now) {
    client_info_t i;
    i.addr = addr_to_string(c.addr);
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

    i.id = id_to_string(c.session_id);
    i.addr_changes = c.addr_changes;
    i.conns_in_use = 0;
    for (int k = 0; k < max_slot_num; k++) {
        const server_slot_t &s = c.slots[k];
        if (!s.known) continue;
        client_slot_info_t t;
        t.slot = k;
        t.addr = addr_to_string(s.addr);
        t.listen = addr_to_string(s.listen_addr);
        t.age_ms = elapsed(now, s.addr_since);
        t.recv_idle_ms = elapsed(now, s.last_recv_time);
        t.stale = t.recv_idle_ms >= slot_fresh_time;
        t.reports_ok = s.heard_recently();
        t.key_number = s.key_number;
        if (!t.stale) i.conns_in_use++;
        t.rx_fec_pkt = s.rx_pkt;
        t.rx_fec_byte = s.rx_byte;
        t.tx_fec_pkt = s.tx_pkt;
        t.tx_fec_byte = s.tx_byte;
        i.slots.push_back(t);
    }
    i.conns = (int)i.slots.size();

    i.ips = ip_of(i.addr);
    std::set<std::string> others;  // connections in use may come from several addresses
    for (size_t k = 0; k < i.slots.size(); k++) {
        if (!i.slots[k].stale && ip_of(i.slots[k].addr) != i.ips) others.insert(ip_of(i.slots[k].addr));
    }
    if (!others.empty()) i.ips += str_printf(" (+%d)", (int)others.size());
    return i;
}

// {"pkt":..,"byte":..,"fec_pkt":..,"fec_byte":..}, the shape used by client and status replies
static std::string traffic_json(u64_t pkt, u64_t byte, u64_t fec_pkt, u64_t fec_byte) {
    return "{\"pkt\":" + json_u64(pkt) + ",\"byte\":" + json_u64(byte) +
           ",\"fec_pkt\":" + json_u64(fec_pkt) + ",\"fec_byte\":" + json_u64(fec_byte) + "}";
}

static std::string fec_json(u64_t fec_pkt, u64_t fec_byte) {
    return "{\"fec_pkt\":" + json_u64(fec_pkt) + ",\"fec_byte\":" + json_u64(fec_byte) + "}";
}

// the fields of one connection, without the braces
static std::string slot_json(const client_slot_info_t &s) {
    return "\"slot\":" + json_u64(s.slot) + ",\"addr\":" + json_str(s.addr) + ",\"listen\":" + json_str(s.listen) +
           ",\"state\":" + json_str(slot_state_str(s)) + ",\"age_ms\":" + json_u64(s.age_ms) +
           ",\"recv_idle_ms\":" + json_u64(s.recv_idle_ms) + ",\"rx\":" + fec_json(s.rx_fec_pkt, s.rx_fec_byte) +
           ",\"tx\":" + fec_json(s.tx_fec_pkt, s.tx_fec_byte) + ",\"key_number\":" + json_u64(s.key_number) +
           ",\"reports\":" + json_str(reports_str(s));
}

static std::string client_json(const client_info_t &i) {
    std::string r = "{";
    r += "\"addr\":" + json_str(i.addr);
    r += ",\"listen\":" + json_str(i.listen);
    r += ",\"first_seen_ms\":" + json_u64(i.first_seen_ms);
    r += ",\"recv_idle_ms\":" + json_u64(i.recv_idle_ms);
    r += ",\"idle_ms\":" + json_u64(i.idle_ms);
    r += ",\"sessions\":" + json_u64(i.sessions);
    r += ",\"rx\":" + traffic_json(i.rx_pkt, i.rx_byte, i.rx_fec_pkt, i.rx_fec_byte);
    r += ",\"tx\":" + traffic_json(i.tx_pkt, i.tx_byte, i.tx_fec_pkt, i.tx_fec_byte);
    r += ",\"id\":" + json_str(i.id);
    r += ",\"addr_changes\":" + json_u64(i.addr_changes);
    r += ",\"connections\":[";
    for (size_t k = 0; k < i.slots.size(); k++) {
        if (k) r += ",";
        r += "{" + slot_json(i.slots[k]) + "}";
    }
    r += "]}";
    return r;
}

static std::string client_show_text(const client_info_t &i) {
    vector<vector<string> > rows;
    rows.push_back({"id", i.id});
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
    rows.push_back({"connections", str_printf("%d in use, %d known, %llu address changes", i.conns_in_use, i.conns, (unsigned long long)i.addr_changes)});

    vector<vector<string> > conns;
    conns.push_back({"SLOT", "KEY", "ADDRESS", "LISTEN", "STATE", "AGE", "LAST RECV", "REPORTS", "RX FEC PKT", "RX FEC BYTES", "TX FEC PKT", "TX FEC BYTES"});
    for (size_t k = 0; k < i.slots.size(); k++) {
        const client_slot_info_t &s = i.slots[k];
        conns.push_back({json_u64(s.slot), json_u64(s.key_number), s.addr, s.listen, slot_state_str(s), fmt_duration(s.age_ms),
                         fmt_duration(s.recv_idle_ms), reports_str(s), json_u64(s.rx_fec_pkt), fmt_bytes(s.rx_fec_byte), json_u64(s.tx_fec_pkt), fmt_bytes(s.tx_fec_byte)});
    }
    return fmt_table(rows) + "\n" + fmt_table(conns);
}

// clients are looked up by session id or by the exact string address_t::to_str() prints, for any of their connections.
// address_t::from_str() is not used on request data because it exits the process on bad input.
static conn_info_t *find_client(const std::string &s) {
    for (auto it = conn_manager.mp.begin(); it != conn_manager.mp.end(); it++) {
        conn_info_t &c = *it->second;
        if (id_to_string(c.session_id) == s) return &c;
        for (int k = 0; k < max_slot_num; k++) {
            if (c.slots[k].known && addr_to_string(c.slots[k].addr) == s) return &c;
        }
    }
    return 0;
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
        clients.push_back(get_client_info(*it->second, now));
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
    rows.push_back({"ID", "ADDRESS", "CONNS", "FIRST SEEN", "LAST RECV", "SESSIONS", "RX PKT", "RX BYTES", "TX PKT", "TX BYTES"});
    for (size_t k = 0; k < clients.size(); k++) {
        const client_info_t &i = clients[k];
        rows.push_back({i.id, i.ips, str_printf("%d/%d", i.conns_in_use, i.conns), fmt_duration(i.first_seen_ms), fmt_duration(i.recv_idle_ms),
                        json_u64(i.sessions), json_u64(i.rx_pkt), fmt_bytes(i.rx_byte), json_u64(i.tx_pkt), fmt_bytes(i.tx_byte)});
    }
    std::string r = fmt_table(rows);
    r += str_printf("%d client%s (max %d)\n", (int)clients.size(), clients.size() == 1 ? "" : "s", max_conn_num);
    return reply_ok(r);
}

static std::string cmd_client_show(bool json, const std::string &name) {
    conn_info_t *c = find_client(name);
    if (c == 0) return reply_err("no such client: " + name);
    client_info_t i = get_client_info(*c, get_current_time());
    if (json) return reply_ok(client_json(i) + "\n");
    return reply_ok(client_show_text(i));
}

static std::string cmd_client_kill(bool json, const std::string &name) {
    conn_info_t *c = find_client(name);
    if (c == 0) return reply_err("no such client: " + name);
    client_info_t i = get_client_info(*c, get_current_time());

    conn_manager.kill(c->session_id);

    mylog(log_info, "client %s id %s killed by mgmt, rx pkt=%llu byte=%llu, tx pkt=%llu byte=%llu\n", i.addr.c_str(), i.id.c_str(),
          (unsigned long long)i.rx_pkt, (unsigned long long)i.rx_byte, (unsigned long long)i.tx_pkt, (unsigned long long)i.tx_byte);

    if (json) return reply_ok(client_json(i) + "\n");
    return reply_ok("killed " + i.addr + "\n");
}

static std::string cmd_conns_list(bool json) {
    u64_t now = get_current_time();
    vector<vector<string> > rows;
    rows.push_back({"CLIENT", "SERVER", "ID", "SLOT", "KEY", "STATE", "AGE", "LAST RECV"});
    std::string r = "{\"connections\":[";
    int clients = 0;
    for (auto it = conn_manager.mp.begin(); it != conn_manager.mp.end(); it++) {
        client_info_t i = get_client_info(*it->second, now);
        if (!i.slots.empty()) clients++;
        for (size_t k = 0; k < i.slots.size(); k++) {
            const client_slot_info_t &s = i.slots[k];
            if (rows.size() > 1) r += ",";
            r += "{\"id\":" + json_str(i.id) + "," + slot_json(s) + "}";
            rows.push_back({s.addr, s.listen, i.id, json_u64(s.slot), json_u64(s.key_number), slot_state_str(s), fmt_duration(s.age_ms), fmt_duration(s.recv_idle_ms)});
        }
    }
    int conns = (int)rows.size() - 1;
    if (json) return reply_ok(r + "],\"count\":" + json_u64(conns) + ",\"clients\":" + json_u64(clients) + "}\n");
    return reply_ok(fmt_table(rows) + str_printf("%d connection%s, %d client%s\n", conns, conns == 1 ? "" : "s", clients, clients == 1 ? "" : "s"));
}

// server may be empty
static std::string cmd_conns_kill(bool json, const std::string &client, const std::string &server) {
    vector<std::pair<conn_info_t *, int> > found;
    for (auto it = conn_manager.mp.begin(); it != conn_manager.mp.end(); it++) {
        for (int k = 0; k < max_slot_num; k++) {
            const server_slot_t &s = it->second->slots[k];
            if (!s.known || addr_to_string(s.addr) != client) continue;
            if (!server.empty() && addr_to_string(s.listen_addr) != server) continue;
            found.push_back(std::make_pair(it->second, k));
        }
    }
    std::string name = server.empty() ? client : client + " -> " + server;
    if (found.empty()) return reply_err("no such connection: " + name);
    if (found.size() > 1)
        return reply_err(str_printf("%d connections match %s, ", (int)found.size(), name.c_str()) +
                         (server.empty() ? "give the server address too" : "use client kill"));

    conn_info_t &c = *found[0].first;
    int slot = found[0].second;
    client_info_t i = get_client_info(c, get_current_time());
    for (size_t k = 0; k < i.slots.size(); k++) {
        const client_slot_info_t &s = i.slots[k];
        if (s.slot != slot) continue;
        c.slots[slot].kill();
        mylog(log_info, "connection %s -> %s of client %s killed by mgmt\n", s.addr.c_str(), s.listen.c_str(), i.id.c_str());
        if (json) return reply_ok("{\"id\":" + json_str(i.id) + "," + slot_json(s) + "}\n");
        return reply_ok("killed " + s.addr + " -> " + s.listen + "\n");
    }
    return reply_err("no such connection: " + name);
}

//------------------------------------------------------------------------------
// status

static void add_inner_stat(inner_stat_t &a, const inner_stat_t &b) {
    a.input_packet_num += b.input_packet_num;
    a.input_packet_size += b.input_packet_size;
    a.output_packet_num += b.output_packet_num;
    a.output_packet_size += b.output_packet_size;
}

static void add_listen_stat(listen_stat_t &a, const listen_stat_t &b) {
    add_inner_stat(a.fec_to_normal, b.fec_to_normal);
    add_inner_stat(a.normal_to_fec, b.normal_to_fec);
    a.drop_oversize += b.drop_oversize;
    a.drop_invalid += b.drop_invalid;
    a.drop_conn_limit += b.drop_conn_limit;
    a.drop_replay += b.drop_replay;
    a.drop_unknown_session += b.drop_unknown_session;
    a.drop_killed += b.drop_killed;
    a.fec_drop.late += b.fec_drop.late;
    a.fec_drop.replay += b.fec_drop.replay;
    a.fec_drop.duplicate += b.fec_drop.duplicate;
    a.fec_drop.malformed += b.fec_drop.malformed;
    a.fec_drop.decode_failed += b.fec_drop.decode_failed;
    a.fec_drop.incomplete += b.fec_drop.incomplete;
}

static u64_t drop_sum(const listen_stat_t &s) {
    return s.drop_oversize + s.drop_invalid + s.drop_conn_limit + s.drop_replay + s.drop_unknown_session + s.drop_killed;
}

// all FEC decoder discards except late packets, which are normal with redundancy
static u64_t fec_drop_sum(const listen_stat_t &s) {
    const fec_drop_stat_t &f = s.fec_drop;
    return f.replay + f.duplicate + f.malformed + f.decode_failed + f.incomplete;
}

// "clients", "rx", "tx", "drop" and "fec_drop" of one listen row or of the total
static std::string listen_stat_json(u64_t clients, const listen_stat_t &s) {
    const inner_stat_t &rx = s.fec_to_normal;
    const inner_stat_t &tx = s.normal_to_fec;
    const fec_drop_stat_t &f = s.fec_drop;
    std::string r = "\"clients\":" + json_u64(clients);
    r += ",\"rx\":" + traffic_json(rx.output_packet_num, rx.output_packet_size, rx.input_packet_num, rx.input_packet_size);
    r += ",\"tx\":" + traffic_json(tx.input_packet_num, tx.input_packet_size, tx.output_packet_num, tx.output_packet_size);
    r += ",\"drop\":{\"oversize\":" + json_u64(s.drop_oversize) + ",\"invalid\":" + json_u64(s.drop_invalid) +
         ",\"conn_limit\":" + json_u64(s.drop_conn_limit) + ",\"replay\":" + json_u64(s.drop_replay) +
         ",\"unknown_session\":" + json_u64(s.drop_unknown_session) + ",\"killed\":" + json_u64(s.drop_killed) + "}";
    r += ",\"fec_drop\":{\"late\":" + json_u64(f.late) + ",\"replay\":" + json_u64(f.replay) +
         ",\"duplicate\":" + json_u64(f.duplicate) + ",\"malformed\":" + json_u64(f.malformed) +
         ",\"decode_failed\":" + json_u64(f.decode_failed) + ",\"incomplete\":" + json_u64(f.incomplete) + "}";
    return r;
}

static vector<string> listen_stat_row(const std::string &name, const listen_stat_t &s) {
    const inner_stat_t &rx = s.fec_to_normal;
    const inner_stat_t &tx = s.normal_to_fec;
    return {name,
            json_u64(rx.output_packet_num), fmt_bytes(rx.output_packet_size), json_u64(rx.input_packet_num), fmt_bytes(rx.input_packet_size),
            json_u64(tx.input_packet_num), fmt_bytes(tx.input_packet_size), json_u64(tx.output_packet_num), fmt_bytes(tx.output_packet_size),
            json_u64(drop_sum(s)), json_u64(s.fec_drop.late), json_u64(fec_drop_sum(s))};
}

static std::string version_full() {
    return gitversion[0] ? std::string(gitversion) : std::string("unknown");
}

static std::string version_short() {
    return gitversion[0] ? std::string(gitversion).substr(0, 10) : std::string("unknown");
}

static std::string fmt_wall_time(time_t t) {
    char buf[64] = "unknown";
    struct tm tm_buf;
    if (t != 0 && localtime_r(&t, &tm_buf) != 0) {
        strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S %z", &tm_buf);
    }
    return buf;
}

static std::string fmt_seconds_range(int min, int max) {
    return min == max ? str_printf("%ds", min) : str_printf("%d-%ds", min, max);
}

// status of a client-mode instance: its connection pool
static std::string cmd_client_status(bool json) {
    const client_pool_t &p = client_pool;
    u64_t now = get_current_time();

    struct row_t {
        const pool_conn_t *c;
        std::string state;
    };
    vector<row_t> conns;
    for (int k = 0; k < pool_size; k++) {
        const pool_slot_t &s = p.slots[k];
        if (s.cur) conns.push_back({s.cur, s.failed ? "failed" : conn_state_str(s.cur->state)});
        if (s.next) conns.push_back({s.next, conn_state_str(s.next->state)});
        for (auto it = p.draining.begin(); it != p.draining.end(); it++) {
            if ((*it)->slot == k) conns.push_back({*it, conn_state_str((*it)->state)});
        }
    }
    u64_t replaced = p.replaced_num[reason_time] + p.replaced_num[reason_failed];
    std::string lifetime = conn_lifetime_max != 0 ? fmt_seconds_range(conn_lifetime_min, conn_lifetime_max) : "no limit";

    if (json) {
        std::string r = "{\"mode\":\"client\",\"version\":" + json_str(version_full());
        r += ",\"start_time\":" + json_u64(p.start_wall);
        r += ",\"uptime_ms\":" + json_u64(elapsed(now, p.start_time));
        r += ",\"id\":" + json_str(id_to_string(p.session_id));
        r += ",\"pool\":{\"size\":" + json_u64(pool_size) + ",\"lifetime_min_ms\":" + (conn_lifetime_max ? json_u64(conn_lifetime_min * 1000ull) : "null") +
             ",\"lifetime_max_ms\":" + (conn_lifetime_max ? json_u64(conn_lifetime_max * 1000ull) : "null") + "}";
        r += ",\"probing\":{\"wait_min_ms\":" + json_u64(probe_wait_min * 1000ull) + ",\"wait_max_ms\":" + json_u64(probe_wait_max * 1000ull) +
             ",\"interval_ms\":" + json_u64(probe_interval) + ",\"count\":" + json_u64(probe_count) + "}";
        r += ",\"replaced\":{\"time\":" + json_u64(p.replaced_num[reason_time]) + ",\"failed\":" + json_u64(p.replaced_num[reason_failed]) + "}";
        r += ",\"avoided\":[";
        bool first = true;
        for (size_t k = 0; k < p.avoid_until.size(); k++) {
            if (p.avoid_until[k] <= now) continue;
            if (!first) r += ",";
            first = false;
            r += "{\"addr\":" + json_str(addr_to_string(server_addr_list[k])) + ",\"left_ms\":" + json_u64(p.avoid_until[k] - now) + "}";
        }
        r += "],\"connections\":[";
        for (size_t k = 0; k < conns.size(); k++) {
            const pool_conn_t &c = *conns[k].c;
            u64_t age = elapsed(now, c.opened);
            bool has_left = c.lifetime != 0 && c.state != conn_draining;
            if (k) r += ",";
            r += "{\"slot\":" + json_u64(c.slot) + ",\"state\":" + json_str(conns[k].state) + ",\"source_port\":" + json_u64(c.source_port) +
                 ",\"destination\":" + json_str(addr_to_string(server_addr_list[c.dest])) + ",\"age_ms\":" + json_u64(age) +
                 ",\"lifetime_ms\":" + (c.lifetime ? json_u64(c.lifetime) : "null") +
                 ",\"left_ms\":" + (has_left ? json_u64(elapsed(c.lifetime, age)) : "null") +
                 ",\"replaced\":" + (c.replaced == reason_none ? "null" : json_str(conn_reason_str(c.replaced))) +
                 ",\"recv_idle_ms\":" + (c.last_recv_time ? json_u64(elapsed(now, c.last_recv_time)) : "null") +
                 ",\"tx\":" + fec_json(c.tx_pkt, c.tx_byte) + ",\"rx\":" + fec_json(c.rx_pkt, c.rx_byte) +
                 ",\"key_number\":" + json_u64(c.key_number) +
                 ",\"confirmed_ms\":" + (c.last_confirmed ? json_u64(elapsed(now, c.last_confirmed)) : "null") +
                 ",\"probes_sent\":" + json_u64(c.probe_cnt) + "}";
        }
        r += "]}\n";
        return reply_ok(r);
    }

    vector<vector<string> > head;
    head.push_back({"version", version_short()});
    head.push_back({"started", fmt_wall_time((time_t)p.start_wall)});
    head.push_back({"uptime", fmt_duration(elapsed(now, p.start_time))});
    head.push_back({"id", id_to_string(p.session_id)});
    head.push_back({"pool", str_printf("%d connection%s, lifetime %s", pool_size, pool_size == 1 ? "" : "s", lifetime.c_str())});
    head.push_back({"probing", str_printf("wait %s, interval %dms, count %d", fmt_seconds_range(probe_wait_min, probe_wait_max).c_str(), probe_interval, probe_count)});
    head.push_back({"replaced", str_printf("%llu (time %llu, failed %llu)", (unsigned long long)replaced,
                                           (unsigned long long)p.replaced_num[reason_time], (unsigned long long)p.replaced_num[reason_failed])});
    const int max_avoided_shown = 10;
    int avoided = 0;
    for (size_t k = 0; k < p.avoid_until.size(); k++) {
        if (p.avoid_until[k] <= now) continue;
        if (++avoided > max_avoided_shown) continue;
        head.push_back({avoided == 1 ? "avoided" : "", addr_to_string(server_addr_list[k]) + " (" + fmt_duration(p.avoid_until[k] - now) + " left)"});
    }
    if (avoided > max_avoided_shown) head.push_back({"", str_printf("and %d more", avoided - max_avoided_shown)});

    vector<vector<string> > rows;
    rows.push_back({"SLOT", "KEY", "STATE", "SOURCE PORT", "DESTINATION", "AGE", "LIFETIME", "LEFT", "REPLACED", "LAST RECV", "CONFIRMED", "PROBE",
                    "TX FEC PKT", "TX FEC BYTES", "RX FEC PKT", "RX FEC BYTES"});
    for (size_t k = 0; k < conns.size(); k++) {
        const pool_conn_t &c = *conns[k].c;
        u64_t age = elapsed(now, c.opened);
        bool has_left = c.lifetime != 0 && c.state != conn_draining;
        rows.push_back({json_u64(c.slot), json_u64(c.key_number), conns[k].state, json_u64(c.source_port), addr_to_string(server_addr_list[c.dest]), fmt_duration(age),
                        c.lifetime ? fmt_duration(c.lifetime) : "-", has_left ? fmt_duration(elapsed(c.lifetime, age)) : "-",
                        conn_reason_str(c.replaced), c.last_recv_time ? fmt_duration(elapsed(now, c.last_recv_time)) : "-",
                        c.last_confirmed ? fmt_duration(elapsed(now, c.last_confirmed)) : "-",
                        c.probe_cnt ? str_printf("%d/%d", c.probe_cnt, probe_count) : "-",
                        json_u64(c.tx_pkt), fmt_bytes(c.tx_byte), json_u64(c.rx_pkt), fmt_bytes(c.rx_byte)});
    }
    return reply_ok(fmt_table(head) + "\n" + fmt_table(rows));
}

static std::string cmd_status(bool json) {
    vector<listen_info_t> listen;
    time_t start_wall;
    u64_t start_ms;
    get_server_status(listen, start_wall, start_ms);
    u64_t uptime_ms = elapsed(get_current_time(), start_ms);

    // clients per listen socket, matched by the counters they point to
    unordered_map<const listen_stat_t *, u64_t> clients_of;
    for (auto it = conn_manager.mp.begin(); it != conn_manager.mp.end(); it++) {
        clients_of[it->second->listen_stat]++;
    }

    listen_stat_t total;
    u64_t total_clients = 0;
    vector<u64_t> clients(listen.size());
    for (size_t k = 0; k < listen.size(); k++) {
        auto it = clients_of.find(listen[k].stat);
        clients[k] = it == clients_of.end() ? 0 : it->second;
        total_clients += clients[k];
        add_listen_stat(total, *listen[k].stat);
    }

    if (json) {
        std::string r = "{\"version\":" + json_str(version_full());
        r += ",\"start_time\":" + json_u64((u64_t)start_wall);
        r += ",\"uptime_ms\":" + json_u64(uptime_ms);
        r += ",\"clients\":{\"count\":" + json_u64(conn_manager.mp.size()) + ",\"max\":" + json_u64(max_conn_num) + "}";
        r += ",\"confirm_window_ms\":" + json_u64(confirm_window * 1000ull);
        r += ",\"listen\":[";
        for (size_t k = 0; k < listen.size(); k++) {
            if (k) r += ",";
            r += "{\"addr\":" + json_str(addr_to_string(listen[k].addr)) + "," + listen_stat_json(clients[k], *listen[k].stat) + "}";
        }
        r += "],\"total\":{" + listen_stat_json(total_clients, total) + "}}\n";
        return reply_ok(r);
    }

    vector<vector<string> > head;
    head.push_back({"version", version_short()});
    head.push_back({"started", fmt_wall_time(start_wall)});
    head.push_back({"uptime", fmt_duration(uptime_ms)});
    head.push_back({"clients", str_printf("%d (max %d)", (int)conn_manager.mp.size(), max_conn_num)});
    head.push_back({"confirm window", str_printf("%ds", confirm_window)});

    vector<vector<string> > rows;
    rows.push_back({"LISTEN", "RX PKT", "RX BYTES", "RX FEC PKT", "RX FEC BYTES",
                    "TX PKT", "TX BYTES", "TX FEC PKT", "TX FEC BYTES", "DROP", "FEC LATE", "FEC DROP"});
    for (size_t k = 0; k < listen.size(); k++) {
        rows.push_back(listen_stat_row(addr_to_string(listen[k].addr), *listen[k].stat));
    }
    rows.push_back(listen_stat_row("TOTAL", total));

    return reply_ok(fmt_table(head) + "\n" + fmt_table(rows));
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

    if (cmd == "status") {
        if (v.size() != 2) return reply_err("usage: status");
        return program_mode == client_mode ? cmd_client_status(json) : cmd_status(json);
    }

    if (cmd == "client") {
        const char *usage = "usage: client list | client show <id|addr> | client kill <id|addr>";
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

    if (cmd == "conns") {
        const char *usage = "usage: conns list | conns kill <client addr> [<server addr>]";
        if (program_mode != server_mode) return reply_err("conns commands are only available in server mode");
        if (v.size() == 3 && v[2] == "list") return cmd_conns_list(json);
        if ((v.size() == 4 || v.size() == 5) && v[2] == "kill") return cmd_conns_kill(json, v[3], v.size() == 5 ? v[4] : "");
        return reply_err(usage);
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
