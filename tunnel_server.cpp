/*
 * tunnel.cpp
 *
 *  Created on: Oct 26, 2017
 *      Author: root
 */

#include "tunnel.h"
#if !defined(__MINGW32__)
#include <sys/resource.h>
#endif

static void conn_timer_cb(struct ev_loop *loop, struct ev_timer *watcher, int revents);
static void fec_encode_cb(struct ev_loop *loop, struct ev_timer *watcher, int revents);
static void remote_cb(struct ev_loop *loop, struct ev_io *watcher, int revents);

// one listen socket of the server. watcher.data points back to this struct.
struct listen_sock_t {
    int fd;
    address_t addr;  // bound address, read once at startup
    ev_io watcher;
    listen_stat_t stat;  // counters for speederctl status; clients point here through conn_info_t::listen_stat and server_slot_t::listen_stat
};
// sized once before any watcher is started, never resized afterwards, so watcher and stat addresses stay valid
static std::vector<listen_sock_t> listen_socks;

static time_t server_start_wall = 0;  // wall-clock start time, for display
static u64_t server_start_ms = 0;     // get_current_time() at start (monotonic), for the uptime

void get_server_status(std::vector<listen_info_t> &listen, time_t &start_wall, u64_t &start_ms) {
    listen.clear();
    for (size_t i = 0; i < listen_socks.size(); i++) {
        listen_info_t li;
        li.addr = listen_socks[i].addr;
        li.stat = &listen_socks[i].stat;
        listen.push_back(li);
    }
    start_wall = server_start_wall;
    start_ms = server_start_ms;
}

// make sure the open file limit leaves room for all listen sockets; raise the soft limit if needed
static void check_fd_limit_for_listen(size_t listen_num) {
#if !defined(__MINGW32__)
    rlim_t need = (rlim_t)listen_num + 256;  // margin for timers, -r sockets, mgmt and log
    struct rlimit rl;
    if (getrlimit(RLIMIT_NOFILE, &rl) != 0) return;
    if (rl.rlim_cur == RLIM_INFINITY || rl.rlim_cur >= need) return;

    rlim_t old_cur = rl.rlim_cur;
    rlim_t new_cur = need;
    if (rl.rlim_max != RLIM_INFINITY && new_cur > rl.rlim_max) new_cur = rl.rlim_max;
    if (new_cur > old_cur) {
        rl.rlim_cur = new_cur;
        if (setrlimit(RLIMIT_NOFILE, &rl) == 0) {
            mylog(log_info, "raised open file limit from %llu to %llu for %d listen addresses\n",
                  (unsigned long long)old_cur, (unsigned long long)new_cur, (int)listen_num);
        } else {
            new_cur = old_cur;
        }
    }
    if (new_cur < need) {
        mylog(log_warn, "open file limit %llu is low for %d listen addresses, consider raising ulimit -n\n",
              (unsigned long long)new_cur, (int)listen_num);
    }
#endif
}

enum tmp_mode_t { is_from_remote = 0,
                  is_fec_timeout,
                  is_conn_timer };

void data_from_remote_or_fec_timeout_or_conn_timer(conn_info_t &conn_info, fd64_t fd64, tmp_mode_t mode) {
    int ret;

    char data[buf_len];
    int data_len;
    u32_t conv;
    // fd64_t fd64=events[idx].data.u64;
    // mylog(log_trace,"events[idx].data.u64 >u32_t(-1),%llu\n",(u64_t)events[idx].data.u64);

    // assert(fd_manager.exist_info(fd64));
    // ip_port_t ip_port=fd_manager.get_info(fd64).ip_port;

    // conn_info_t &conn_info=conn_manager.find(ip_port);
    address_t &addr = conn_info.addr;

    int out_n = -2;
    char **out_arr;
    int *out_len;
    my_time_t *out_delay;

    dest_t dest;
    dest.type = type_slot;
    dest.cook = 1;
    dest.session_id = conn_info.session_id;
    dest.pkt_type = pkt_s2c_data;

    if (mode == is_fec_timeout) {
        assert(fd64 == 0);
        // uint64_t value;
        // if((ret=read(fd_manager.to_fd(fd64), &value, 8))!=8)
        //{
        //	mylog(log_trace,"fd_manager.to_fd(fd64), &value, 8)!=8 ,%d\n",ret);
        //	continue;
        // }
        // if(value==0)
        //{
        //	mylog(log_trace,"value==0\n");
        //	continue;
        // }
        // assert(value==1);
        from_normal_to_fec(conn_info, 0, 0, out_n, out_arr, out_len, out_delay);
    } else if (mode == is_conn_timer) {
        assert(fd64 == 0);
        // uint64_t value;
        // read(conn_info.timer.get_timer_fd(), &value, 8);
        conn_info.conv_manager.s.clear_inactive();
        if (debug_force_flush_fec) {
            from_normal_to_fec(conn_info, 0, 0, out_n, out_arr, out_len, out_delay);
        }

        conn_info.stat.report_as_server(addr);
        return;
    } else if (mode == is_from_remote) {
        if (!fd_manager.exist(fd64))  // fd64 has been closed
        {
            mylog(log_warn, "!fd_manager.exist(fd64)\n");
            return;
        }

        // fd64_t &fd64 =conn_info.remote_fd64;
        assert(conn_info.conv_manager.s.is_data_used(fd64));

        conv = conn_info.conv_manager.s.find_conv_by_data(fd64);
        conn_info.conv_manager.s.update_active_time(conv);
        conn_info.update_active_time();

        int fd = fd_manager.to_fd(fd64);
        data_len = recv(fd, data, max_data_len + 1, 0);

        if (data_len == max_data_len + 1) {
            mylog(log_warn, "huge packet from upper level, data_len > %d, packet truncated, dropped\n", max_data_len);
            return;
        }

        mylog(log_trace, "received a packet from udp_fd,len:%d,conv=%d\n", data_len, conv);

        if (data_len < 0) {
            mylog(log_debug, "udp fd,recv_len<0 continue,%s\n", get_sock_error());

            return;
        }

        if (!disable_mtu_warn && data_len >= mtu_warn) {
            mylog(log_warn, "huge packet,data len=%d (>=%d).strongly suggested to set a smaller mtu at upper level,to get rid of this warn\n ", data_len, mtu_warn);
        }

        char *new_data;
        int new_len;
        put_conv(conv, data, data_len, new_data, new_len);

        from_normal_to_fec(conn_info, new_data, new_len, out_n, out_arr, out_len, out_delay);
    } else {
        assert(0 == 1);
    }

    mylog(log_trace, "out_n=%d\n", out_n);
    if (out_n <= 0) return;
    // one packet per connection in turn
    unsigned char slots[max_slot_num];
    int slot_n = conn_info.get_send_slots(slots);
    if (slot_n == 0) return;
    for (int i = 0; i < out_n; i++) {
        dest.slot = slots[conn_info.send_turn++ % slot_n];
        delay_send(out_delay[i], dest, out_arr[i], out_len[i]);
    }
}

static void send_probe_reply(listen_sock_t *ls, address_t &addr, const session_header_t &probe, char *payload, int len) {
    dest_t dest;
    dest.type = type_fd_addr;
    dest.inner.fd_addr.fd = ls->fd;
    dest.inner.fd_addr.addr = addr;
    dest.cook = 1;
    dest.session_id = probe.session_id;
    dest.pkt_type = pkt_s2c_probe_reply;
    dest.slot = probe.slot;
    dest.key_number = probe.key_number;
    delay_send(0, dest, payload, len);
}

// a data or keepalive packet with the highest number so far decides where the slot is now
static void update_slot(conn_info_t &conn_info, listen_sock_t *ls, address_t &addr, const session_header_t &h) {
    server_slot_t &s = conn_info.slots[h.slot];
    u64_t now = get_current_time();
    bool same = s.known && s.listen_fd == ls->fd && s.addr == addr;
    // after a kill, a late packet of the connection that had the slot before must not take it over
    if (!same && ((!s.known && !s.killed) || h.number > s.highest_number)) {
        if (s.known) {
            conn_info.addr_changes++;
            if (log_level >= log_debug) {
                char from[max_addr_len], to[max_addr_len];  // get_str() uses one static buffer
                s.addr.to_str(from);
                addr.to_str(to);
                mylog(log_debug, "client %016llx slot %d moved from %s to %s on %s\n", h.session_id, (int)h.slot, from, to, ls->addr.get_str());
            }
        }
        s.known = 1;
        s.killed = 0;  // replaced
        s.addr = addr;
        s.listen_fd = ls->fd;
        s.listen_addr = ls->addr;
        s.listen_stat = &ls->stat;
        s.key_number = h.key_number;
        s.addr_since = now;
        same = true;
    }
    if (h.number > s.highest_number) {
        s.highest_number = h.number;
        s.key_number = h.key_number;
    }
    if (same) s.last_recv_time = now;

    if (h.number >= conn_info.highest_number) {
        conn_info.highest_number = h.number;
        conn_info.addr = s.addr;
        conn_info.local_listen_fd = s.listen_fd;
        conn_info.local_listen_addr = s.listen_addr;
        conn_info.listen_stat = s.listen_stat;
    }
}

static void local_listen_cb(struct ev_loop *loop, struct ev_io *watcher, int revents) {
    assert(!(revents & EV_ERROR));

    listen_sock_t *ls = (listen_sock_t *)watcher->data;
    int local_listen_fd = ls->fd;
    int ret;

    mylog(log_trace, "events[idx].data.u64 == (u64_t)local_listen_fd\n");
    char data[buf_len];
    int data_len;
    address_t::storage_t udp_new_addr_in = {0};
    socklen_t udp_new_addr_len = sizeof(address_t::storage_t);
    if ((data_len = recvfrom(local_listen_fd, data, max_data_len + 1, 0,
                             (struct sockaddr *)&udp_new_addr_in, &udp_new_addr_len)) == -1) {
        mylog(log_error, "recv_from error,this shouldn't happen,err=%s,but we can try to continue\n", get_sock_error());
        return;
    };

    if (data_len == max_data_len + 1) {
        mylog(log_warn, "huge packet, data_len > %d, packet truncated, dropped\n", max_data_len);
        ls->stat.drop_oversize++;
        return;
    }

    address_t addr;
    addr.from_sockaddr((struct sockaddr *)&udp_new_addr_in, udp_new_addr_len);

    mylog(log_trace, "Received packet from %s,len: %d\n", addr.get_str(), data_len);

    if (!disable_mtu_warn && data_len >= mtu_warn)  ///////////////////////delete this for type 0 in future
    {
        mylog(log_warn, "huge packet,data len=%d (>=%d).strongly suggested to set a smaller mtu at upper level,to get rid of this warn\n ", data_len, mtu_warn);
    }

    if (de_cook(data, data_len) != 0) {
        mylog(log_debug, "de_cook error");
        ls->stat.drop_invalid++;
        return;
    }

    session_header_t header;
    if (get_session_header(data, data_len, header) != 0 ||
        (header.type != pkt_c2s_data && header.type != pkt_c2s_keepalive && header.type != pkt_c2s_probe)) {
        mylog(log_debug, "invalid session header\n");
        ls->stat.drop_invalid++;
        return;
    }
    char *payload = data + session_header_len;
    data_len -= session_header_len;

    conn_info_t *conn_info_p = conn_manager.find(header.session_id);
    if (conn_info_p == 0) {
        if (header.type != pkt_c2s_data) {  // only data creates a client
            ls->stat.drop_unknown_session++;
            return;
        }
        if (conn_manager.mp.size() >= max_conn_num) {
            mylog(log_warn, "new connection %s ignored bc max_conn_num exceed\n", addr.get_str());
            ls->stat.drop_conn_limit++;
            return;
        }

        conn_info_t &conn_info = conn_manager.insert(header.session_id);
        conn_info_p = &conn_info;
        conn_info.addr = addr;
        conn_info.loop = ev_default_loop(0);
        conn_info.first_seen_time = get_current_time();

        // u64_t fec_fd64=conn_info.fec_encode_manager.get_timer_fd64();
        // mylog(log_debug,"fec_fd64=%llu\n",fec_fd64);
        // ev.events = EPOLLIN;
        // ev.data.u64 = fec_fd64;
        // ret = epoll_ctl(epoll_fd, EPOLL_CTL_ADD, fd_manager.to_fd(fec_fd64), &ev);

        // fd_manager.get_info(fec_fd64).ip_port=ip_port;

        conn_info.timer.data = &conn_info;
        ev_init(&conn_info.timer, conn_timer_cb);
        ev_timer_set(&conn_info.timer, 0, timer_interval / 1000.0);
        ev_timer_start(loop, &conn_info.timer);

        // conn_info.timer.add_fd64_to_epoll(epoll_fd);
        // conn_info.timer.set_timer_repeat_us(timer_interval*1000);

        // mylog(log_debug,"conn_info.timer.get_timer_fd64()=%llu\n",conn_info.timer.get_timer_fd64());

        // u64_t timer_fd64=conn_info.timer.get_timer_fd64();
        // fd_manager.get_info(timer_fd64).ip_port=ip_port;

        conn_info.fec_encode_manager.set_data(&conn_info);
        conn_info.fec_encode_manager.set_loop_and_cb(loop, fec_encode_cb);

        mylog(log_info, "new connection from %s, session id %016llx\n", addr.get_str(), header.session_id);
    }
    conn_info_t &conn_info = *conn_info_p;

    if (!conn_info.replay_window.accept(header.number)) {
        mylog(log_debug, "packet number %llu of client %016llx repeated or too old\n", header.number, header.session_id);
        ls->stat.drop_replay++;
        return;
    }
    if (conn_info.slots[header.slot].is_killed(header.key_number)) {
        ls->stat.drop_killed++;
        return;
    }

    if (header.type == pkt_c2s_probe) {
        // may come from a connection that is only being tested, so it does not change where the slot is
        server_slot_t &slot = conn_info.slots[header.slot];
        if (slot.known && slot.listen_fd == ls->fd && slot.addr == addr) {
            slot.last_recv_time = conn_info.last_recv_time = get_current_time();
        }
        if (data_len == probe_len) send_probe_reply(ls, addr, header, payload, data_len);
        return;
    }

    update_slot(conn_info, ls, addr, header);
    conn_info.update_active_time();
    conn_info.last_recv_time = get_current_time();  // only packets from the client count here
    if (header.type == pkt_c2s_keepalive) return;

    conn_info.slots[header.slot].rx_pkt++;
    conn_info.slots[header.slot].rx_byte += data_len;
    int out_n;
    char **out_arr;
    int *out_len;
    my_time_t *out_delay;
    from_fec_to_normal(conn_info, payload, data_len, out_n, out_arr, out_len, out_delay, &ls->stat);

    mylog(log_trace, "out_n= %d\n", out_n);
    for (int i = 0; i < out_n; i++) {
        u32_t conv;
        char *new_data;
        int new_len;
        if (get_conv(conv, out_arr[i], out_len[i], new_data, new_len) != 0) {
            mylog(log_debug, "get_conv failed");
            continue;
        }

        if (!conn_info.conv_manager.s.is_conv_used(conv)) {
            if (conn_info.conv_manager.s.get_size() >= max_conv_num) {
                mylog(log_warn, "ignored new udp connect bc max_conv_num exceed\n");
                continue;
            }

            int new_udp_fd;
            ret = new_connected_socket2(new_udp_fd, remote_addr, out_addr, out_interface);

            if (ret != 0) {
                mylog(log_warn, "[%s]new_connected_socket failed\n", addr.get_str());
                continue;
            }

            fd64_t fd64 = fd_manager.create(new_udp_fd);
            // ev.events = EPOLLIN;
            // ev.data.u64 = fd64;
            // ret = epoll_ctl(epoll_fd, EPOLL_CTL_ADD, new_udp_fd, &ev);

            conn_info.conv_manager.s.insert_conv(conv, fd64);

            ev_io &io_watcher = fd_manager.get_info(fd64).io_watcher;
            io_watcher.u64 = fd64;
            io_watcher.data = &conn_info;

            ev_init(&io_watcher, remote_cb);
            ev_io_set(&io_watcher, new_udp_fd, EV_READ);
            ev_io_start(conn_info.loop, &io_watcher);

            mylog(log_info, "[%s]new conv %x,fd %d created,fd64=%llu\n", addr.get_str(), conv, new_udp_fd, fd64);
        }
        conn_info.conv_manager.s.update_active_time(conv);
        fd64_t fd64 = conn_info.conv_manager.s.find_data_by_conv(conv);
        dest_t dest;
        dest.type = type_fd64;
        dest.inner.fd64 = fd64;
        delay_send(out_delay[i], dest, new_data, new_len);
    }
}

static void remote_cb(struct ev_loop *loop, struct ev_io *watcher, int revents) {
    assert(!(revents & EV_ERROR));

    conn_info_t &conn_info = *((conn_info_t *)watcher->data);
    fd64_t fd64 = watcher->u64;

    data_from_remote_or_fec_timeout_or_conn_timer(conn_info, fd64, is_from_remote);
}

static void fifo_cb(struct ev_loop *loop, struct ev_io *watcher, int revents) {
    assert(!(revents & EV_ERROR));

    int fifo_fd = watcher->fd;

    char buf[buf_len];
    int len = read(fifo_fd, buf, sizeof(buf));
    if (len < 0) {
        mylog(log_warn, "fifo read failed len=%d,errno=%s\n", len, get_sock_error());
        return;
    }
    buf[len] = 0;
    handle_command(buf);
}

static void delay_manager_cb(struct ev_loop *loop, struct ev_timer *watcher, int revents) {
    assert(!(revents & EV_ERROR));

    // uint64_t value;
    // read(delay_manager.get_timer_fd(), &value, 8);
    // mylog(log_trace,"events[idx].data.u64 == (u64_t)delay_manager.get_timer_fd()\n");

    // do nothing
}

static void fec_encode_cb(struct ev_loop *loop, struct ev_timer *watcher, int revents) {
    assert(!(revents & EV_ERROR));

    conn_info_t &conn_info = *((conn_info_t *)watcher->data);

    data_from_remote_or_fec_timeout_or_conn_timer(conn_info, 0, is_fec_timeout);
}

static void conn_timer_cb(struct ev_loop *loop, struct ev_timer *watcher, int revents) {
    assert(!(revents & EV_ERROR));

    conn_info_t &conn_info = *((conn_info_t *)watcher->data);

    data_from_remote_or_fec_timeout_or_conn_timer(conn_info, 0, is_conn_timer);
}

static void prepare_cb(struct ev_loop *loop, struct ev_prepare *watcher, int revents) {
    assert(!(revents & EV_ERROR));

    delay_manager.check();
}

static void global_timer_cb(struct ev_loop *loop, struct ev_timer *watcher, int revents) {
    assert(!(revents & EV_ERROR));

    // uint64_t value;
    // read(timer.get_timer_fd(), &value, 8);
    conn_manager.clear_inactive();
    mylog(log_trace, "events[idx].data.u64==(u64_t)timer.get_timer_fd()\n");
}

int tunnel_server_event_loop() {
    int i, j, k;
    int ret;
    int yes = 1;
    // int epoll_fd;
    // int remote_fd;

    server_start_wall = time(0);
    server_start_ms = get_current_time();

    assert(!listen_addr_list.empty());
    if (listen_addr_from_options) {
        check_fd_limit_for_listen(listen_addr_list.size());
    }
    listen_socks.resize(listen_addr_list.size());
    for (size_t i = 0; i < listen_addr_list.size(); i++) {
        listen_sock_t &ls = listen_socks[i];
        if (listen_addr_from_options)
            new_listen_socket3(ls.fd, listen_addr_list[i]);
        else
            new_listen_socket2(ls.fd, listen_addr_list[i]);  // -l: unchanged behavior and messages

        ls.addr = listen_addr_list[i];
        address_t::storage_t bound_addr_in = {0};
        socklen_t bound_addr_len = sizeof(address_t::storage_t);
        if (getsockname(ls.fd, (struct sockaddr *)&bound_addr_in, &bound_addr_len) == 0) {
            ls.addr.from_sockaddr((struct sockaddr *)&bound_addr_in, bound_addr_len);
        }
    }

    // epoll_fd = epoll_create1(0);
    // assert(epoll_fd>0);

    // const int max_events = 4096;
    // struct epoll_event ev, events[max_events];
    // if (epoll_fd < 0) {
    //	mylog(log_fatal,"epoll return %d\n", epoll_fd);
    //	myexit(-1);
    // }

    struct ev_loop *loop = ev_default_loop(0);
    assert(loop != NULL);

    // ev.events = EPOLLIN;
    // ev.data.u64 = local_listen_fd;
    // ret = epoll_ctl(epoll_fd, EPOLL_CTL_ADD, local_listen_fd, &ev);
    // if (ret!=0) {
    //	mylog(log_fatal,"add  udp_listen_fd error\n");
    //	myexit(-1);
    // }
    for (size_t i = 0; i < listen_socks.size(); i++) {
        listen_sock_t &ls = listen_socks[i];
        ev_io_init(&ls.watcher, local_listen_cb, ls.fd, EV_READ);
        ls.watcher.data = &ls;
        ev_io_start(loop, &ls.watcher);
    }

    // ev.events = EPOLLIN;
    // ev.data.u64 = delay_manager.get_timer_fd();
    // ret = epoll_ctl(epoll_fd, EPOLL_CTL_ADD, delay_manager.get_timer_fd(), &ev);
    // if (ret!= 0) {
    //	mylog(log_fatal,"add delay_manager.get_timer_fd() error\n");
    //	myexit(-1);
    // }

    delay_manager.set_loop_and_cb(loop, delay_manager_cb);

    // mylog(log_debug," delay_manager.get_timer_fd() =%d\n", delay_manager.get_timer_fd());

    if (!listen_addr_from_options) {
        mylog(log_info, "now listening at %s\n", local_addr.get_str());  // unchanged for -l, scripts may parse it
    } else {
        mylog(log_info, "now listening at %d addresses:\n", (int)listen_socks.size());
        for (size_t i = 0; i < listen_socks.size(); i++) {
            mylog(log_info, "    %s\n", listen_socks[i].addr.get_str());
        }
    }

    // my_timer_t timer;
    // timer.add_fd_to_epoll(epoll_fd);
    // timer.set_timer_repeat_us(timer_interval*1000);

    ev_timer global_timer;
    ev_init(&global_timer, global_timer_cb);
    ev_timer_set(&global_timer, 0, timer_interval / 1000.0);
    ev_timer_start(loop, &global_timer);

    // mylog(log_debug," timer.get_timer_fd() =%d\n",timer.get_timer_fd());

    struct ev_io fifo_watcher;

    int fifo_fd = -1;

    if (fifo_file[0] != 0) {
        fifo_fd = create_fifo(fifo_file);
        // ev.events = EPOLLIN;
        // ev.data.u64 = fifo_fd;

        // ret = epoll_ctl(epoll_fd, EPOLL_CTL_ADD, fifo_fd, &ev);
        // if (ret!= 0) {
        // mylog(log_fatal,"add fifo_fd to epoll error %s\n",strerror(errno));
        // myexit(-1);
        //}
        ev_io_init(&fifo_watcher, fifo_cb, fifo_fd, EV_READ);
        ev_io_start(loop, &fifo_watcher);

        mylog(log_info, "fifo_file=%s\n", fifo_file);
    }

    mgmt_init(loop);

    ev_prepare prepare_watcher;
    ev_init(&prepare_watcher, prepare_cb);
    ev_prepare_start(loop, &prepare_watcher);

    ev_run(loop, 0);

    mylog(log_warn, "ev_run returned\n");
    myexit(0);

    /*
    while(1)////////////////////////
    {

            if(about_to_exit) myexit(0);

            int nfds = epoll_wait(epoll_fd, events, max_events, 180 * 1000);
            if (nfds < 0) {  //allow zero
                    if(errno==EINTR  )
                    {
                            mylog(log_info,"epoll interrupted by signal,continue\n");
                    }
                    else
                    {
                            mylog(log_fatal,"epoll_wait return %d,%s\n", nfds,strerror(errno));
                            myexit(-1);
                    }
            }
            int idx;
            for (idx = 0; idx < nfds; ++idx)
            {
                    if(events[idx].data.u64==(u64_t)timer.get_timer_fd())
                    {

                    }

                    else if (events[idx].data.u64 == (u64_t)fifo_fd)
                    {

                    }

                    else if (events[idx].data.u64 == (u64_t)local_listen_fd)
                    {


                    }
                else if (events[idx].data.u64 == (u64_t)delay_manager.get_timer_fd()) {

                    }
                    else if (events[idx].data.u64 >u32_t(-1))
                    {


                    }
                    else
                    {
                            mylog(log_fatal,"unknown fd,this should never happen\n");
                            myexit(-1);
                    }
            }

    }*/

    return 0;
}
