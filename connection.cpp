/*
 * connection.cpp
 *
 *  Created on: Sep 23, 2017
 *      Author: root
 */

#include "connection.h"

// const int disable_conv_clear=0;//a udp connection in the multiplexer is called conversation in this program,conv for short.

const int disable_conn_clear = 0;  // a raw connection is called conn.

int report_interval = 0;
int confirm_window = 3;

void server_clear_function(u64_t u64)  // used in conv_manager in server mode.for server we have to use one udp fd for one conv(udp connection),
// so we have to close the fd when conv expires
{
    fd64_t fd64 = u64;
    assert(fd_manager.exist(fd64));
    ev_io &watcher = fd_manager.get_info(fd64).io_watcher;

    struct ev_loop *loop = ((conn_info_t *)watcher.data)->loop;

    ev_io_stop(loop, &watcher);

    fd_manager.fd64_close(fd64);
}

////////////////////////////////////////////////////////////////////

conn_manager_t::conn_manager_t() {
    mp.reserve(10007);
    clear_it = mp.end();
    last_clear_time = 0;
}
conn_info_t *conn_manager_t::find(u64_t session_id) {
    auto it = mp.find(session_id);
    return it == mp.end() ? 0 : it->second;
}
conn_info_t &conn_manager_t::insert(u64_t session_id) {
    assert(mp.find(session_id) == mp.end());
    conn_info_t *p = new conn_info_t;
    p->session_id = session_id;
    mp[session_id] = p;
    return *p;
}
int conn_manager_t::erase(unordered_map<u64_t, conn_info_t *>::iterator erase_it) {
    delete (erase_it->second);
    mp.erase(erase_it);
    return 0;
}
int conn_manager_t::kill(u64_t session_id) {
    auto it = mp.find(session_id);
    if (it == mp.end()) return -1;
    if (clear_it == it) clear_it++;  // keep the iterator of clear_inactive0() valid
    erase(it);
    return 0;
}

bool server_slot_t::is_killed(u16_t number) {
    if (!killed || number != killed_key_number) return false;
    u64_t now = get_current_time();
    if (killed_until == 0) killed_until = now + killed_conn_time;
    if (now < killed_until) return true;
    killed = 0;  // the client cannot replace it, for example because its source port is fixed
    return false;
}

int conn_info_t::get_send_slots(unsigned char *out) {
    u64_t now = get_current_time();
    int n = 0, last = -1;
    for (int i = 0; i < max_slot_num; i++) {
        if (!slots[i].known) continue;
        if (now - slots[i].last_recv_time < slot_fresh_time) out[n++] = i;
        if (last < 0 || slots[i].last_recv_time > slots[last].last_recv_time) last = i;
    }
    if (n == 0 && last >= 0) out[n++] = last;
    return n;
}
int conn_info_t::get_send_fd(int slot, int len, address_t *&to, u16_t &key_number) {
    server_slot_t &s = slots[slot];
    if (!s.known) return -1;
    s.tx_pkt++;
    s.tx_byte += len;
    s.listen_stat->normal_to_fec.output_packet_num++;
    s.listen_stat->normal_to_fec.output_packet_size += len;
    to = &s.addr;
    key_number = s.key_number;
    return s.listen_fd;
}

int conn_manager_t::clear_inactive() {
    if (get_current_time() - last_clear_time > conn_clear_interval) {
        last_clear_time = get_current_time();
        return clear_inactive0();
    }
    return 0;
}

int conn_manager_t::clear_inactive0() {
    // mylog(log_info,"called\n");
    unordered_map<u64_t, conn_info_t *>::iterator it;
    unordered_map<u64_t, conn_info_t *>::iterator old_it;

    if (disable_conn_clear) return 0;

    // map<uint32_t,uint64_t>::iterator it;
    int cnt = 0;
    it = clear_it;  // TODO,write it back
    int size = mp.size();
    int num_to_clean = size / conn_clear_ratio + conn_clear_min;  // clear 1/10 each time,to avoid latency glitch

    // mylog(log_trace,"mp.size() %d\n", size);

    num_to_clean = min(num_to_clean, (int)mp.size());
    u64_t current_time = get_current_time();

    // mylog(log_info,"here size=%d\n",(int)mp.size());
    for (;;) {
        if (cnt >= num_to_clean) break;
        if (mp.begin() == mp.end()) break;
        if (it == mp.end()) {
            it = mp.begin();
        }

        if (it->second->conv_manager.s.get_size() > 0) {
            // mylog(log_info,"[%s:%d]size %d \n",my_ntoa(get_u64_h(it->first)),get_u64_l(it->first),(int)it->second->conv_manager.get_size());
            it++;
        } else if (current_time < it->second->last_active_time + server_conn_timeout) {
            it++;
        } else {
            address_t &tmp_addr = it->second->addr;
            mylog(log_info, "{%s} inactive conn cleared \n", tmp_addr.get_str());
            old_it = it;
            it++;
            erase(old_it);
        }
        cnt++;
    }
    clear_it = it;
    return 0;
}
