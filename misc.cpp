/*
 * misc.cpp
 *
 *  Created on: Oct 26, 2017
 *      Author: root
 */

#include "misc.h"
#include "packet_key.h"
#include <set>
#include "mgmt.h"

char fifo_file[1000] = "";

int mtu_warn = 1350;

int disable_mtu_warn = 1;
int disable_fec = 0;

int debug_force_flush_fec = 0;

int jitter_min = 0 * 1000;
int jitter_max = 0 * 1000;

int output_interval_min = 0 * 1000;
int output_interval_max = 0 * 1000;

int fix_latency = 0;

address_t local_addr, remote_addr;

std::vector<address_t> listen_addr_list;
int listen_addr_from_options = 0;
std::vector<address_t> server_addr_list;
int pool_size = 1;
int conn_lifetime_min = 0, conn_lifetime_max = 0;
int probe_wait_min = 3, probe_wait_max = 7;
int probe_interval = 500;
int probe_count = 5;
address_t *out_addr = 0;
char *out_interface = 0;
// u32_t local_ip_uint32,remote_ip_uint32=0;
// char local_ip[100], remote_ip[100];
// int local_port = -1, remote_port = -1;

conn_manager_t conn_manager;
delay_manager_t delay_manager;
fd_manager_t fd_manager;

int time_mono_test = 0;

int delay_capacity = 0;

// char sub_net[100] = "10.22.22.0";
// u32_t sub_net_uint32 = 0;

char local_address[100] = "";
u32_t local_address_uint32 = 0;

char remote_address[100] = "";
u32_t remote_address_uint32 = 0;

char tun_dev[100] = "";

int keep_reconnect = 0;

int tun_mtu = 1500;

int mssfix = default_mtu;

int manual_set_tun = 0;
int persist_tun = 0;

char rs_par_str[rs_str_len] = "20:10";

// update a per-client counter and, on the server, the same counter of the client's current listen socket
static inline void stat_add_input(inner_stat_t &a, inner_stat_t *b, int len) {
    a.input_packet_num++;
    a.input_packet_size += len;
    if (b) {
        b->input_packet_num++;
        b->input_packet_size += len;
    }
}
static inline void stat_add_output(inner_stat_t &a, inner_stat_t *b, int len) {
    a.output_packet_num++;
    a.output_packet_size += len;
    if (b) {
        b->output_packet_num++;
        b->output_packet_size += len;
    }
}

int from_normal_to_fec(conn_info_t &conn_info, char *data, int len, int &out_n, char **&out_arr, int *&out_len, my_time_t *&out_delay) {
    static my_time_t out_delay_buf[max_fec_packet_num + 100] = {0};
    // FEC packets sent are counted per listen address in conn_info_t::get_send_fd(), where the connection is known
    // static int out_len_buf[max_fec_packet_num+100]={0};
    // static int counter=0;
    out_delay = out_delay_buf;
    // out_len=out_len_buf;
    inner_stat_t &inner_stat = conn_info.stat.normal_to_fec;
    inner_stat_t *listen_stat = conn_info.listen_stat ? &conn_info.listen_stat->normal_to_fec : 0;
    if (disable_fec) {
        if (data == 0) {
            out_n = 0;
            return 0;
        }
        // assert(data!=0);
        stat_add_input(inner_stat, listen_stat, len);
        stat_add_output(inner_stat, 0, len);

        out_n = 1;
        static char *data_static;
        data_static = data;
        static int len_static;
        len_static = len;
        out_arr = &data_static;
        out_len = &len_static;
        out_delay[0] = 0;

    } else {
        if (data != 0) {
            stat_add_input(inner_stat, listen_stat, len);
        }
        // counter++;

        conn_info.fec_encode_manager.input(data, len);

        // if(counter%5==0)
        // conn_info.fec_encode_manager.input(0,0);

        // int n;
        // char **s_arr;
        // int s_len;

        conn_info.fec_encode_manager.output(out_n, out_arr, out_len);

        if (out_n > 0) {
            my_time_t common_latency = 0;
            my_time_t first_packet_time = conn_info.fec_encode_manager.get_first_packet_time();

            if (fix_latency == 1 && conn_info.fec_encode_manager.get_type() == 0) {
                my_time_t current_time = get_current_time_us();
                my_time_t tmp;
                assert(first_packet_time != 0);
                // mylog(log_info,"current_time=%llu first_packlet_time=%llu   fec_pending_time=%llu\n",current_time,first_packet_time,(my_time_t)fec_pending_time);
                if ((my_time_t)conn_info.fec_encode_manager.get_pending_time() >= (current_time - first_packet_time)) {
                    tmp = (my_time_t)conn_info.fec_encode_manager.get_pending_time() - (current_time - first_packet_time);
                    // mylog(log_info,"tmp=%llu\n",tmp);
                } else {
                    tmp = 0;
                    // mylog(log_info,"0\n");
                }
                common_latency += tmp;
            }

            common_latency += random_between(jitter_min, jitter_max);

            out_delay_buf[0] = common_latency;

            for (int i = 1; i < out_n; i++) {
                out_delay_buf[i] = out_delay_buf[i - 1] + (my_time_t)(random_between(output_interval_min, output_interval_max) / (out_n - 1));
            }
        }

        if (out_n > 0) {
            log_bare(log_trace, "seq= %u ", read_u32(out_arr[0]));
        }
        for (int i = 0; i < out_n; i++) {
            stat_add_output(inner_stat, 0, out_len[i]);

            log_bare(log_trace, "%d ", out_len[i]);
        }

        log_bare(log_trace, "\n");
    }

    mylog(log_trace, "from_normal_to_fec input_len=%d,output_n=%d\n", len, out_n);

    // for(int i=0;i<n;i++)
    //{
    // delay_send(0,dest,s_arr[i],s_len);
    //}
    // delay_send(0,dest,data,len);
    // delay_send(1000*1000,dest,data,len);
    return 0;
}
int from_fec_to_normal(conn_info_t &conn_info, char *data, int len, int &out_n, char **&out_arr, int *&out_len, my_time_t *&out_delay, listen_stat_t *ls) {
    static my_time_t out_delay_buf[max_blob_packet_num + 100] = {0};
    out_delay = out_delay_buf;
    inner_stat_t &inner_stat = conn_info.stat.fec_to_normal;
    inner_stat_t *listen_stat = ls ? &ls->fec_to_normal : 0;
    if (disable_fec) {
        assert(data != 0);
        stat_add_input(inner_stat, listen_stat, len);
        stat_add_output(inner_stat, listen_stat, len);

        if (data == 0) {
            out_n = 0;
            return 0;
        }
        out_n = 1;
        static char *data_static;
        data_static = data;
        static int len_static;
        len_static = len;
        out_arr = &data_static;
        out_len = &len_static;
        out_delay[0] = 0;
    } else {
        if (data != 0) {
            stat_add_input(inner_stat, listen_stat, len);
        }

        conn_info.fec_decode_manager.input(data, len, ls ? &ls->fec_drop : 0);

        // int n;char ** s_arr;int* len_arr;
        conn_info.fec_decode_manager.output(out_n, out_arr, out_len);
        for (int i = 0; i < out_n; i++) {
            out_delay_buf[i] = 0;

            stat_add_output(inner_stat, listen_stat, out_len[i]);
        }
    }

    mylog(log_trace, "from_fec_to_normal input_len=%d,output_n=%d,input_seq=%u\n", len, out_n, read_u32(data));

    //	printf("<n:%d>",n);
    /*
    for(int i=0;i<n;i++)
    {
            delay_send(0,dest,s_arr[i],len_arr[i]);
            //s_arr[i][len_arr[i]]=0;
            //printf("<%s>\n",s_arr[i]);
    }*/
    // my_send(dest,data,len);
    return 0;
}

int delay_send(my_time_t delay, const dest_t &dest, char *data, int len) {
    // int rand=random()%100;
    // mylog(log_info,"rand = %d\n",rand);

    if (dest.cook && random_drop != 0) {
        if (get_fake_random_number() % 10000 < (u32_t)random_drop) {
            return 0;
        }
    }
    return delay_manager.add(delay, dest, data, len);
    ;
}

int print_parameter() {
    mylog(log_info, "jitter_min=%d jitter_max=%d output_interval_min=%d output_interval_max=%d fec_timeout=%d fec_mtu=%d fec_queue_len=%d fec_mode=%d\n",
          jitter_min / 1000, jitter_max / 1000, output_interval_min / 1000, output_interval_max / 1000, g_fec_par.timeout / 1000, g_fec_par.mtu, g_fec_par.queue_len, g_fec_par.mode);
    mylog(log_info, "fec_str=%s\n", rs_par_str);
    mylog(log_info, "fec_inner_parameter=%s\n", g_fec_par.rs_to_str());
    return 0;
}
int handle_command(char *s) {
    int len = strlen(s);
    while (len >= 1 && s[len - 1] == '\n')
        s[len - 1] = 0;
    mylog(log_info, "got data from fifo,len=%d,s=[%s]\n", len, s);
    int a = -1, b = -1;
    if (strncmp(s, "fec", strlen("fec")) == 0) {
        mylog(log_info, "got command [fec]\n");
        char tmp_str[max_fec_packet_num * 10 + 100];
        fec_parameter_t tmp_par;
        sscanf(s, "fec %s", tmp_str);
        /*
        if(a<1||b<0||a+b>254)
        {
                mylog(log_warn,"invalid value\n");
                return -1;
        }*/
        int ret = tmp_par.rs_from_str(tmp_str);
        if (ret != 0) {
            mylog(log_warn, "failed to parse [%s]\n", tmp_str);
            return -1;
        }
        int version = g_fec_par.version;
        g_fec_par.copy_fec(tmp_par);
        g_fec_par.version = version + 1;
        strcpy(rs_par_str, tmp_str);
        // g_fec_data_num=a;
        // g_fec_redundant_num=b;
    } else if (strncmp(s, "mtu", strlen("mtu")) == 0) {
        mylog(log_info, "got command [mtu]\n");
        sscanf(s, "mtu %d", &a);
        if (a < 100 || a > 2000) {
            mylog(log_warn, "invalid value\n");
            return -1;
        }
        g_fec_par.mtu = a;
        g_fec_par.version++;  // make existing connections pick up the change
    } else if (strncmp(s, "queue-len", strlen("queue-len")) == 0) {
        mylog(log_info, "got command [queue-len]\n");
        sscanf(s, "queue-len %d", &a);
        if (a < 1 || a > 10000) {
            mylog(log_warn, "invalid value\n");
            return -1;
        }
        g_fec_par.queue_len = a;
        g_fec_par.version++;
    } else if (strncmp(s, "mode", strlen("mode")) == 0) {
        mylog(log_info, "got command [mode]\n");
        sscanf(s, "mode %d", &a);
        if (a != 0 && a != 1) {
            mylog(log_warn, "invalid value\n");
            return -1;
        }
        if (g_fec_par.mode != a) {
            g_fec_par.mode = a;

            assert(g_fec_par.rs_from_str(rs_par_str) == 0);  // re parse rs_par_str,not necessary at the moment, for further use
            g_fec_par.version++;
        }
    } else if (strncmp(s, "timeout", strlen("timeout")) == 0) {
        mylog(log_info, "got command [timeout]\n");
        sscanf(s, "timeout %d", &a);
        if (a < 0 || a > 1000) {
            mylog(log_warn, "invalid value\n");
            return -1;
        }
        g_fec_par.timeout = a * 1000;
        g_fec_par.version++;
    } else {
        mylog(log_info, "unknown command\n");
    }
    print_parameter();

    return 0;
}

static void empty_cb(struct ev_loop *loop, struct ev_timer *watcher, int revents) {
}
int unit_test() {
    {
        union test_t {
            u64_t u64;
            char arry[8];
        } test111;

        assert((void *)&test111.u64 == (void *)&test111.arry[0]);
        // printf("%llx,%llx\n",&ttt.u64,&ttt.arry[0]);

        //		printf("%lld\n",get_fake_random_number_64());
        //		printf("%lld\n",get_fake_random_number_64());
        //		printf("%lld\n",get_fake_random_number_64());

        //		printf("%x\n",get_fake_random_number());
        //		printf("%x\n",get_fake_random_number());
        //		printf("%x\n",get_fake_random_number());

        char buf[10];
        get_fake_random_chars(buf, 10);
        for (int i = 0; i < 10; i++)
            printf("<%d>", (int)buf[i]);
        printf("\n");

        get_fake_random_chars(buf, 10);
        for (int i = 0; i < 10; i++)
            printf("<%d>", (int)buf[i]);
        printf("\n");
    }

    int i, j, k;
    void *code = fec_new(3, 6);
    char arr[6][100] =
        {
            "aaa", "bbb", "ccc", "ddd", "eee", "fff"};
    char *data[6];
    for (i = 0; i < 6; i++) {
        data[i] = arr[i];
    }
    rs_encode2(3, 6, data, 3);
    // printf("%d %d",(int)(unsigned char)arr[5][0],(int)('a'^'b'^'c'^'d'^'e'));

    for (i = 0; i < 6; i++) {
        printf("<%s>", data[i]);
    }

    data[0] = 0;
    // data[1]=0;
    // data[5]=0;

    int ret = rs_decode2(3, 6, data, 3);
    printf("ret:%d\n", ret);

    for (i = 0; i < 6; i++) {
        printf("<%s>", data[i]);
    }
    fec_free(code);

    char arr2[6][100] =
        {
            "aaa11111", "", "ccc333333333", "ddd444", "eee5555", "ff6666"};
    blob_encode_t blob_encode;
    for (int i = 0; i < 6; i++)
        blob_encode.input(arr2[i], strlen(arr2[i]));

    char **output;
    int shard_len;
    blob_encode.output(7, output, shard_len);

    printf("<shard_len:%d>", shard_len);
    blob_decode_t blob_decode;
    for (int i = 0; i < 7; i++) {
        blob_decode.input(output[i], shard_len);
    }

    char **decode_output;
    int *len_arr;
    int num;

    ret = blob_decode.output(num, decode_output, len_arr);

    printf("<num:%d,ret:%d>\n", num, ret);
    for (int i = 0; i < num; i++) {
        char buf[1000] = {0};
        memcpy(buf, decode_output[i], len_arr[i]);
        printf("<%d:%s>", len_arr[i], buf);
    }
    printf("\n");
    static fec_encode_manager_t fec_encode_manager;
    static fec_decode_manager_t fec_decode_manager;

    // dynamic_update_fec=0;

    fec_encode_manager.set_loop_and_cb(ev_default_loop(0), empty_cb);

    {
        string a = "11111";
        string b = "22";
        string c = "33333333";

        fec_encode_manager.input((char *)a.c_str(), a.length());
        fec_encode_manager.input((char *)b.c_str(), b.length());
        fec_encode_manager.input((char *)c.c_str(), c.length());
        fec_encode_manager.input(0, 0);

        int n;
        char **s_arr;
        int *len;

        fec_encode_manager.output(n, s_arr, len);
        printf("<n:%d,len:%d>", n, len[0]);

        for (int i = 0; i < n; i++) {
            fec_decode_manager.input(s_arr[i], len[i]);
        }

        {
            int n;
            char **s_arr;
            int *len_arr;
            fec_decode_manager.output(n, s_arr, len_arr);
            printf("<n:%d>", n);
            for (int i = 0; i < n; i++) {
                s_arr[i][len_arr[i]] = 0;
                printf("<%s>\n", s_arr[i]);
            }
        }
    }

    {
        string a = "aaaaaaa";
        string b = "bbbbbbbbbbbbb";
        string c = "ccc";

        fec_encode_manager.input((char *)a.c_str(), a.length());
        fec_encode_manager.input((char *)b.c_str(), b.length());
        fec_encode_manager.input((char *)c.c_str(), c.length());
        fec_encode_manager.input(0, 0);

        int n;
        char **s_arr;
        int *len;

        fec_encode_manager.output(n, s_arr, len);
        printf("<n:%d,len:%d>", n, len[0]);

        for (int i = 0; i < n; i++) {
            if (i == 1 || i == 3 || i == 5 || i == 0)
                fec_decode_manager.input(s_arr[i], len[i]);
        }

        {
            int n;
            char **s_arr;
            int *len_arr;
            fec_decode_manager.output(n, s_arr, len_arr);
            printf("<n:%d>", n);
            for (int i = 0; i < n; i++) {
                s_arr[i][len_arr[i]] = 0;
                printf("<%s>\n", s_arr[i]);
            }
        }
    }

    printf("ok here.\n");
    for (int i = 0; i < 10; i++) {
        string a = "aaaaaaaaaaaaaaaaaaaaaaa";
        string b = "bbbbbbbbbbbbb";
        string c = "cccccccccccccccccc";

        printf("======\n");
        int n;
        char **s_arr;
        int *len;
        fec_decode_manager.output(n, s_arr, len);

        // fec_encode_manager.reset_fec_parameter(3,2,g_fec_mtu,g_fec_queue_len,g_fec_timeout,1);

        fec_parameter_t &fec_par = fec_encode_manager.get_fec_par();
        fec_par.mtu = g_fec_par.mtu;
        fec_par.queue_len = g_fec_par.queue_len;
        fec_par.timeout = g_fec_par.timeout;
        fec_par.mode = 1;
        fec_par.rs_from_str((char *)"3:2");

        fec_encode_manager.input((char *)a.c_str(), a.length());
        fec_encode_manager.output(n, s_arr, len);

        printf("n=<%d>\n", n);
        assert(n == 1);

        fec_decode_manager.input(s_arr[0], len[0]);

        fec_decode_manager.output(n, s_arr, len);
        assert(n == 1);
        printf("%s\n", s_arr[0]);

        fec_encode_manager.input((char *)b.c_str(), b.length());
        fec_encode_manager.output(n, s_arr, len);
        assert(n == 1);
        // fec_decode_manager.input(s_arr[0],len[0]);

        fec_encode_manager.input((char *)c.c_str(), c.length());
        fec_encode_manager.output(n, s_arr, len);

        assert(n == 3);

        fec_decode_manager.input(s_arr[0], len[0]);
        // printf("n=%d\n",n);

        {
            int n;
            char **s_arr;
            int *len;
            fec_decode_manager.output(n, s_arr, len);
            assert(n == 1);
            printf("%s\n", s_arr[0]);
        }

        fec_decode_manager.input(s_arr[1], len[1]);

        {
            int n;
            char **s_arr;
            int *len;
            fec_decode_manager.output(n, s_arr, len);
            assert(n == 1);
            printf("n=%d\n", n);
            s_arr[0][len[0]] = 0;
            printf("%s\n", s_arr[0]);
        }
    }

    // fec_decode_manager_t::input() discard counting (fec_drop_stat_t), with crafted packets.
    // header: seq(u32) type data_num redundant_num inner_index, then the payload
    {
        static char pkt[buf_len];
        auto make = [](u32_t seq, int type, int data_num, int redundant_num, int idx, int payload_len) -> int {
            write_u32(pkt, seq);
            pkt[4] = (char)type;
            pkt[5] = (char)data_num;
            pkt[6] = (char)redundant_num;
            pkt[7] = (char)idx;
            memset(pkt + 8, 'x', payload_len);
            if (type == 1 && data_num == 0) write_u16(pkt + 8, (u16_t)(payload_len - sizeof(u16_t)));  // mode-1 data packet
            return 8 + payload_len;
        };
        int n;
        char **s_arr;
        int *len;

        // malformed, replay, late, duplicate, decode_failed
        {
            fec_decode_manager_t dec;
            fec_drop_stat_t st;
            dec.input(pkt, 7, &st);  // shorter than the header
            assert(st.malformed == 1);
            dec.input(pkt, make(1, 0, 0, 0, 0, 10), &st);  // mode 0 with data_num 0
            assert(st.malformed == 2);
            dec.input(pkt, make(1, 0, 200, 100, 0, 10), &st);  // too many packets in the group
            assert(st.malformed == 3);

            // mode 1 group 10: the redundant packet says len 10, a data packet of len 20 makes the decode fail
            dec.input(pkt, make(10, 1, 2, 1, 2, 10), &st);
            dec.input(pkt, make(10, 1, 2, 1, 2, 10), &st);  // same index again
            assert(st.duplicate == 1);
            dec.input(pkt, make(10, 1, 0, 0, 0, 20), &st);  // about to decode, max_len != len: data_check_ok == 0
            dec.output(n, s_arr, len);
            assert(n == -1);
            assert(st.decode_failed == 2);
            dec.input(pkt, make(10, 1, 0, 0, 1, 10), &st);  // group invalid and still known: late
            assert(st.late == 1 && st.replay == 0);
            dec.input(pkt, make(10, 0, 3, 3, 0, 10), &st);  // type differs from the group: still rejected as late first
            assert(st.late == 2);
            assert(st.malformed == 3 && st.incomplete == 0);
        }

        // incomplete: a group whose slot is reused before it could be decoded; fast-sent packets are not counted
        {
            fec_decode_manager_t dec;
            fec_drop_stat_t st;
            dec.input(pkt, make(100000, 1, 5, 2, 5, 10), &st);  // one redundant packet of a group of 5+2
            for (u32_t i = 0; i < fec_buff_num; i++) {          // fast-sent data packets of other groups fill all slots
                dec.input(pkt, make(200000 + i, 1, 0, 0, 0, 10), &st);
                dec.output(n, s_arr, len);
                assert(n == 1);
            }
            assert(st.incomplete == 1);  // only the redundant packet; the data packets were delivered
            dec.input(pkt, make(100000, 1, 5, 2, 6, 10), &st);  // its group is gone, the seq is invalid: replay
            assert(st.replay == 1 && st.late == 0);
            dec.input(pkt, make(200001, 1, 0, 0, 0, 10), &st);  // fast send does not close a group: same index is a duplicate
            assert(st.duplicate == 1 && st.late == 0);
            for (u32_t i = 0; i < fec_buff_num; i++) {  // evicting the fast-sent groups counts nothing
                dec.input(pkt, make(300000 + i, 1, 0, 0, 0, 10), &st);
                dec.output(n, s_arr, len);
            }
            assert(st.incomplete == 1);
            assert(st.malformed == 0 && st.duplicate == 1 && st.decode_failed == 0 && st.late == 0);
        }

        // an index outside of the group is malformed, it must not abort the process
        {
            static fec_decode_manager_t dec;  // too large for one more on the stack
            fec_drop_stat_t st;
            assert(dec.input(pkt, make(1, 0, 1, 0, 5, 10), &st) == -1);  // mode 0
            assert(dec.input(pkt, make(2, 1, 1, 0, 5, 10), &st) == -1);  // mode 1
            assert(st.malformed == 2);

            // mode 1 data packet with a bad index, the group size is learned later
            assert(dec.input(pkt, make(3, 1, 0, 0, 5, 10), &st) == 0);
            dec.output(n, s_arr, len);
            assert(n == 1);
            assert(dec.input(pkt, make(3, 1, 2, 1, 2, 10), &st) == -1);
            assert(st.malformed == 3);

            // the group size is known first
            assert(dec.input(pkt, make(4, 1, 2, 1, 2, 10), &st) == 0);
            assert(dec.input(pkt, make(4, 1, 0, 0, 5, 10), &st) == -1);
            assert(st.malformed == 4);

            // x+y==max_fec_packet_num is accepted by rs_from_str(), so the decoder has to accept it too
            assert(dec.input(pkt, make(5, 1, 200, 55, 254, 10), &st) == 0);
            assert(st.malformed == 4);
        }

        // no counters: same calls without drop_stat must not crash
        {
            fec_decode_manager_t dec;
            dec.input(pkt, 7);
            dec.input(pkt, make(10, 1, 2, 1, 2, 10));
            dec.input(pkt, make(10, 1, 0, 0, 0, 20));
        }
        printf("fec_drop_stat_t tests passed\n");
    }

    // siphash, against the vectors of its authors: key 00 01 .. 0f, data 00 01 ..
    {
        unsigned char data[16];
        for (int i = 0; i < 16; i++) data[i] = (unsigned char)i;
        assert(siphash(data, data, 0) == 0x726fdb47dd0e0e31ull);
        assert(siphash(data, data, 1) == 0x74f839c593dc67fdull);
        assert(siphash(data, data, 7) == 0xab0200f58b01d137ull);
        assert(siphash(data, data, 8) == 0x93f5f5799a932462ull);
        assert(siphash(data, data, 15) == 0xa129ca6149be45e5ull);
    }

    // packets of one client and one size must not have bytes, or pairs of bytes, that are always related
    {
        const int size = session_header_len + 100 + 4 + 20 + 1;  // those with an iv of 20 bytes
        std::set<int> last, pair;
        unsigned char key[xor_key_len];
        memcpy(key, get_conn_key(7, 1), sizeof(key));
        assert(memcmp(key, get_conn_key(7, 2), sizeof(key)) != 0);
        assert(memcmp(key, get_conn_key(8, 1), sizeof(key)) != 0);
        assert(memcmp(key, get_conn_key(7, 1), sizeof(key)) == 0);
        for (int i = 0; i < 100000; i++) {
            char buf[buf_len] = {0};
            session_header_t h;
            h.type = pkt_c2s_data;
            h.slot = 0;
            h.session_id = 7;
            h.key_number = 1;
            h.number = i;
            int n = 100;
            put_session_header(buf, n, h);
            do_cook(buf, n);
            if (n != size) continue;
            last.insert((unsigned char)buf[n - 1]);
            pair.insert((unsigned char)(buf[5] ^ buf[n - 21 + 5]));  // a byte of the client id and the iv byte it is xored with
        }
        assert(last.size() > 200 && pair.size() > 200);
    }

    // session header and the replay window
    {
        char buf[buf_len];
        for (int len = 0; len < 100; len += 33) {
            for (int i = 0; i < len; i++) buf[i] = (char)(i * 7);
            session_header_t h, g;
            h.type = pkt_s2c_data;
            h.slot = max_slot_num - 1;
            h.session_id = 0xfedcba9876543210ull;
            h.key_number = 0xffff;
            h.number = max_packet_number - 1;
            int n = len;
            put_session_header(buf, n, h);
            assert(n == len + session_header_len);
            do_cook(buf, n);
            assert(n >= len + session_header_len + 4 + iv_min + 1 && n <= len + session_header_len + 4 + iv_max + 1);
            assert(de_cook(buf, n) == 0 && n == len + session_header_len);
            assert(get_session_header(buf, n, g) == 0);
            assert(g.type == h.type && g.slot == h.slot && g.session_id == h.session_id && g.key_number == h.key_number && g.number == h.number);
            for (int i = 0; i < len; i++) assert(buf[session_header_len + i] == (char)(i * 7));
            assert(get_session_header(buf, session_header_len - 1, g) == -1);
            buf[1] = max_slot_num;
            assert(get_session_header(buf, n, g) == -1);
            buf[1] = 0;
            assert(get_session_header(buf, n, g) == 0);
            buf[0] = 0x04;
            assert(get_session_header(buf, n, g) == -1);
        }

        replay_window_t w;
        assert(w.accept(5) && !w.accept(5) && w.accept(3) && w.accept(0) && !w.accept(3));
        assert(w.accept(5 + replay_window_size - 1) && w.accept(6) && !w.accept(5));  // 5 is just inside, 6 is new
        assert(w.accept(6 + replay_window_size - 1) && !w.accept(5) && !w.accept(6) && w.accept(7));
        assert(w.accept(1000000) && !w.accept(1000000 - replay_window_size) && w.accept(1000000 - replay_window_size + 1));

        // compared with a simple model
        replay_window_t r;
        unordered_set<u64_t> seen;
        u64_t top = 0;
        for (int i = 0; i < 200000; i++) {
            u64_t n = top + random_between(0, 40);
            if (random_between(0, 2) != 0) n -= min(n, (u64_t)random_between(0, replay_window_size + 100));
            if (random_between(0, 20000) == 0) n = top + random_between(replay_window_size - 5, replay_window_size + 5);
            int expect = (i == 0 || n > top || (top - n < replay_window_size && seen.find(n) == seen.end()));
            assert(r.accept(n) == expect);
            seen.insert(n);
            top = max(top, n);
        }
        printf("session tests passed\n");
    }

    // every fifo command has to bump the version, otherwise existing connections ignore the change
    {
        const char *cmds[] = {"mtu 1200", "queue-len 100", "timeout 5"};
        for (int i = 0; i < 3; i++) {
            char cmd[100];
            strcpy(cmd, cmds[i]);
            int version = g_fec_par.version;
            assert(handle_command(cmd) == 0);
            assert(g_fec_par.version == version + 1);
        }
        printf("fifo command tests passed\n");
    }

    myexit(0);
    return 0;
}

// --listen-address, --server-address: one IPv4 or IPv6 address, no port, no brackets. Exits on error.
static void parse_ip_option(const char *option, const char *str, std::vector<address_t> &ips) {
    unsigned char bin[sizeof(struct in6_addr)];
    int family;
    if (inet_pton(AF_INET, str, bin) == 1) {
        family = AF_INET;
    } else if (inet_pton(AF_INET6, str, bin) == 1) {
        family = AF_INET6;
    } else {
        mylog(log_fatal, "invalid --%s %s: expected an IPv4 or IPv6 address without port or brackets\n", option, str);
        myexit(-1);
        return;
    }
    address_t ip;
    ip.from_ip_port_new(family, bin, 0);
    for (size_t i = 0; i < ips.size(); i++) {
        if (memcmp(&ips[i].inner, &ip.inner, sizeof(ip.inner)) == 0) {
            mylog(log_fatal, "duplicate --%s %s\n", option, str);
            myexit(-1);
        }
    }
    ips.push_back(ip);
}

// one decimal port 1-65535, the whole string. returns 0 on success.
static int parse_port_number(const char *str, int &port) {
    if (str[0] < '0' || str[0] > '9') return -1;
    char *end;
    errno = 0;
    unsigned long v = strtoul(str, &end, 10);
    if (errno != 0 || *end != 0 || v < 1 || v > 65535) return -1;
    port = (int)v;
    return 0;
}

// one decimal number from min to max, the whole string. returns 0 on success.
static int parse_number(const char *str, int min, int max, int &value) {
    if (str[0] < '0' || str[0] > '9') return -1;
    char *end;
    errno = 0;
    unsigned long v = strtoul(str, &end, 10);
    if (errno != 0 || *end != 0 || v < (unsigned long)min || v > (unsigned long)max) return -1;
    value = (int)v;
    return 0;
}

// N or N-M, in seconds. Exits on error.
static void parse_seconds_range(const char *option, const char *str, int min, int max, int &value_min, int &value_max) {
    std::string from = str, to = str;
    const char *dash = strchr(str, '-');
    if (dash != NULL) {
        from = std::string(str, dash - str);
        to = dash + 1;
    }
    if (parse_number(from.c_str(), min, max, value_min) != 0 || parse_number(to.c_str(), min, max, value_max) != 0 || value_min > value_max) {
        mylog(log_fatal, "invalid --%s %s: expected seconds or a range like %d-%d, from %d to %d\n", option, str, min, min * 2, min, max);
        myexit(-1);
    }
}

// one number. Exits on error.
static void parse_number_option(const char *option, const char *str, int min, int max, int &value) {
    if (parse_number(str, min, max, value) != 0) {
        mylog(log_fatal, "invalid --%s %s: expected a number from %d to %d\n", option, str, min, max);
        myexit(-1);
    }
}

// --listen-port, --server-port: N or N-M. Exits on error.
static void parse_port_option(const char *option, const char *str, std::vector<int> &ports, std::vector<char> &port_used) {
    char buf[32];
    int from, to;
    const char *dash = strchr(str, '-');
    int ok;
    if (dash == NULL) {
        ok = parse_port_number(str, from) == 0;
        to = from;
    } else {
        size_t len = dash - str;
        ok = len > 0 && len < sizeof(buf);
        if (ok) {
            memcpy(buf, str, len);
            buf[len] = 0;
            ok = parse_port_number(buf, from) == 0 && parse_port_number(dash + 1, to) == 0 && from <= to;
        }
    }
    if (!ok) {
        mylog(log_fatal, "invalid --%s %s: expected a port or a range like 5000-5007, ports 1-65535\n", option, str);
        myexit(-1);
    }
    for (int p = from; p <= to; p++) {
        if (port_used[p]) {
            mylog(log_fatal, "duplicate --%s %d\n", option, p);
            myexit(-1);
        }
        port_used[p] = 1;
        ports.push_back(p);
    }
}

static int is_wildcard_ip(address_t &ip) {
    if (ip.get_type() == AF_INET) return ip.inner.ipv4.sin_addr.s_addr == 0;
    static const unsigned char zero[sizeof(struct in6_addr)] = {0};
    return memcmp(&ip.inner.ipv6.sin6_addr, zero, sizeof(zero)) == 0;
}

static void ip_to_str(address_t &ip, char *s) {
    if (ip.get_type() == AF_INET)
        inet_ntop(AF_INET, &ip.inner.ipv4.sin_addr, s, max_addr_len);
    else
        inet_ntop(AF_INET6, &ip.inner.ipv6.sin6_addr, s, max_addr_len);
}

void process_arg(int argc, char *argv[]) {
    int is_client = 0, is_server = 0;
    int i, j, k;
    int opt;
    static struct option long_options[] =
        {
            {"log-level", required_argument, 0, 1},
            {"log-position", no_argument, 0, 1},
            {"disable-color", no_argument, 0, 1},
            {"enable-color", no_argument, 0, 1},
            {"disable-filter", no_argument, 0, 1},
            {"disable-fec", no_argument, 0, 1},
            {"disable-obscure", no_argument, 0, 1},
            {"disable-xor", no_argument, 0, 1},
            {"disable-checksum", no_argument, 0, 1},
            {"fix-latency", no_argument, 0, 1},
            {"sock-buf", required_argument, 0, 1},
            {"random-drop", required_argument, 0, 1},
            {"report", required_argument, 0, 1},
            {"delay-capacity", required_argument, 0, 1},
            {"mtu", required_argument, 0, 1},
            {"mode", required_argument, 0, 1},
            {"timeout", required_argument, 0, 1},
            {"decode-buf", required_argument, 0, 1},
            {"queue-len", required_argument, 0, 'q'},
            {"fec", required_argument, 0, 'f'},
            {"jitter", required_argument, 0, 'j'},
            {"out-addr", required_argument, 0, 1},
            {"out-interface", required_argument, 0, 1},
            {"key", required_argument, 0, 'k'},
            {"header-overhead", required_argument, 0, 1},
            //{"debug-fec", no_argument,    0, 1},
            {"debug-fec-enc", no_argument, 0, 1},
            {"debug-fec-dec", no_argument, 0, 1},
            {"fifo", required_argument, 0, 1},
            {"mgmt-sock", required_argument, 0, 1},
            {"listen-address", required_argument, 0, 1},
            {"listen-port", required_argument, 0, 1},
            {"server-address", required_argument, 0, 1},
            {"server-port", required_argument, 0, 1},
            {"connections", required_argument, 0, 1},
            {"conn-lifetime", required_argument, 0, 1},
            {"probe-wait", required_argument, 0, 1},
            {"probe-interval", required_argument, 0, 1},
            {"probe-count", required_argument, 0, 1},
            {"confirm-window", required_argument, 0, 1},
            //{"sub-net", required_argument, 0, 1},
            {"local-address", required_argument, 0, 1},
            {"remote-address", required_argument, 0, 1},
            {"tun-dev", required_argument, 0, 1},
            {"tun-mtu", required_argument, 0, 1},
            {"mssfix", required_argument, 0, 1},
            {"keep-reconnect", no_argument, 0, 1},
            {"persist-tun", no_argument, 0, 1},
            {"manual-set-tun", no_argument, 0, 1},
            {"interval", required_argument, 0, 'i'},
            {NULL, 0, 0, 0}};
    int option_index = 0;
    assert(g_fec_par.rs_from_str(rs_par_str) == 0);

    for (i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--unit-test") == 0) {
            unit_test();
            myexit(0);
        }
    }

    for (i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--log-level") == 0) {
            if (i < argc - 1) {
                sscanf(argv[i + 1], "%d", &log_level);
                if (0 <= log_level && log_level < log_end) {
                } else {
                    log_bare(log_fatal, "invalid log_level\n");
                    myexit(-1);
                }
            }
        }
        if (strcmp(argv[i], "--enable-color") == 0) {
            enable_log_color = 1;
        }
        if (strcmp(argv[i], "--disable-color") == 0) {
            enable_log_color = 0;
        }
    }

    mylog(log_info, "argc=%d ", argc);

    for (i = 0; i < argc; i++) {
        log_bare(log_info, "%s ", argv[i]);
    }
    log_bare(log_info, "\n");

    int no_l = 1, no_r = 1;
    int has_listen_address = 0, has_listen_port = 0;
    std::vector<address_t> listen_ips;
    std::vector<int> listen_ports;
    std::vector<char> listen_port_used(65536, 0);
    int has_server_address = 0, has_server_port = 0, has_pool_option = 0, has_probe_option = 0, has_confirm_window = 0;
    std::vector<address_t> server_ips;
    std::vector<int> server_ports;
    std::vector<char> server_port_used(65536, 0);
    while ((opt = getopt_long(argc, argv, "l:r:hcsk:j:f:p:n:i:q:", long_options, &option_index)) != -1) {
        // string opt_key;
        // opt_key+=opt;
        switch (opt) {
            case 'k':
                sscanf(optarg, "%s\n", key_string);
                mylog(log_debug, "key=%s\n", key_string);
                if (strlen(key_string) == 0) {
                    mylog(log_fatal, "key len=0??\n");
                    myexit(-1);
                }
                break;
            case 'j':
                if (strchr(optarg, ':') == 0) {
                    int jitter;
                    sscanf(optarg, "%d\n", &jitter);
                    if (jitter < 0 || jitter > 1000 * 10) {
                        mylog(log_fatal, "jitter must be between 0 and 10,000(10 second)\n");
                        myexit(-1);
                    }
                    jitter_min = 0;
                    jitter_max = jitter;

                } else {
                    sscanf(optarg, "%d:%d\n", &jitter_min, &jitter_max);
                    if (jitter_min < 0 || jitter_max < 0 || jitter_min > jitter_max) {
                        mylog(log_fatal, " must satisfy  0<=jmin<=jmax\n");
                        myexit(-1);
                    }
                }
                jitter_min *= 1000;
                jitter_max *= 1000;
                break;
            case 'i':
                if (strchr(optarg, ':') == 0) {
                    int output_interval = -1;
                    sscanf(optarg, "%d\n", &output_interval);
                    if (output_interval < 0 || output_interval > 1000 * 10) {
                        mylog(log_fatal, "output_interval must be between 0 and 10,000(10 second)\n");
                        myexit(-1);
                    }
                    output_interval_min = output_interval_max = output_interval;
                } else {
                    sscanf(optarg, "%d:%d\n", &output_interval_min, &output_interval_max);
                    if (output_interval_min < 0 || output_interval_max < 0 || output_interval_min > output_interval_max) {
                        mylog(log_fatal, " must satisfy  0<=output_interval_min<=output_interval_max\n");
                        myexit(-1);
                    }
                }
                output_interval_min *= 1000;
                output_interval_max *= 1000;
                break;
            case 'f':
                if (strchr(optarg, ':') == 0) {
                    mylog(log_fatal, "invalid format for f");
                    myexit(-1);
                } else {
                    strcpy(rs_par_str, optarg);
                    // sscanf(optarg,"%d:%d\n",&g_fec_data_num,&g_fec_redundant_num);
                    /*
                    if(g_fec_data_num<1 ||g_fec_redundant_num<0||g_fec_data_num+g_fec_redundant_num>254)
                    {
                            mylog(log_fatal,"fec_data_num<1 ||fec_redundant_num<0||fec_data_num+fec_redundant_num>254\n");
                            myexit(-1);
                    }*/
                }
                break;
            case 'q':
                sscanf(optarg, "%d", &g_fec_par.queue_len);
                if (g_fec_par.queue_len < 1 || g_fec_par.queue_len > 10000) {
                    mylog(log_fatal, "fec_pending_num should be between 1 and 10000\n");
                    myexit(-1);
                }
                break;
            case 'c':
                is_client = 1;
                break;
            case 's':
                is_server = 1;
                break;
            case 'l':
                no_l = 0;
                local_addr.from_str(optarg);
                break;
            case 'r':
                no_r = 0;
                remote_addr.from_str(optarg);
                break;
            case 'h':
                break;
            case 1:
                if (strcmp(long_options[option_index].name, "log-level") == 0) {
                } else if (strcmp(long_options[option_index].name, "disable-filter") == 0) {
                    disable_replay_filter = 1;
                    // enable_log_color=0;
                } else if (strcmp(long_options[option_index].name, "disable-color") == 0) {
                    // enable_log_color=0;
                } else if (strcmp(long_options[option_index].name, "enable-color") == 0) {
                    // enable_log_color=0;
                } else if (strcmp(long_options[option_index].name, "disable-fec") == 0) {
                    disable_fec = 1;
                } else if (strcmp(long_options[option_index].name, "disable-obscure") == 0) {
                    mylog(log_fatal, "--disable-obscure was removed: packets carry a session id that must not appear as constant bytes\n");
                    myexit(-1);
                } else if (strcmp(long_options[option_index].name, "disable-xor") == 0) {
                    mylog(log_info, "xor disabled\n");
                    disable_xor = 1;
                } else if (strcmp(long_options[option_index].name, "disable-checksum") == 0) {
                    mylog(log_fatal, "--disable-checksum was removed: a damaged packet could be taken for another client's\n");
                    myexit(-1);
                } else if (strcmp(long_options[option_index].name, "fix-latency") == 0) {
                    mylog(log_info, "fix-latency enabled\n");
                    fix_latency = 1;
                }

                else if (strcmp(long_options[option_index].name, "log-position") == 0) {
                    enable_log_position = 1;
                } else if (strcmp(long_options[option_index].name, "random-drop") == 0) {
                    sscanf(optarg, "%d", &random_drop);
                    if (random_drop < 0 || random_drop > 10000) {
                        mylog(log_fatal, "random_drop must be between 0 10000 \n");
                        myexit(-1);
                    }
                    mylog(log_info, "random_drop=%d\n", random_drop);
                } else if (strcmp(long_options[option_index].name, "delay-capacity") == 0) {
                    sscanf(optarg, "%d", &delay_capacity);

                    if (delay_capacity < 0) {
                        mylog(log_fatal, "delay_capacity must be >=0 \n");
                        myexit(-1);
                    }
                } else if (strcmp(long_options[option_index].name, "report") == 0) {
                    sscanf(optarg, "%d", &report_interval);

                    if (report_interval <= 0) {
                        mylog(log_fatal, "report_interval must be >0 \n");
                        myexit(-1);
                    }
                } else if (strcmp(long_options[option_index].name, "sock-buf") == 0) {
                    int tmp = -1;
                    sscanf(optarg, "%d", &tmp);
                    if (10 <= tmp && tmp <= 10 * 1024) {
                        socket_buf_size = tmp * 1024;
                    } else {
                        mylog(log_fatal, "sock-buf value must be between 1 and 10240 (kbyte) \n");
                        myexit(-1);
                    }
                } else if (strcmp(long_options[option_index].name, "decode-buf") == 0) {
                    sscanf(optarg, "%d", &fec_buff_num);
                    if (fec_buff_num < 300 || fec_buff_num > 20000) {
                        mylog(log_fatal, "decode-buf value must be between 300 and 20000 (kbyte) \n");
                        myexit(-1);
                    }
                    mylog(log_info, "decode-buf=%d\n", fec_buff_num);
                } else if (strcmp(long_options[option_index].name, "mode") == 0) {
                    sscanf(optarg, "%d", &g_fec_par.mode);
                    if (g_fec_par.mode != 0 && g_fec_par.mode != 1) {
                        mylog(log_fatal, "mode should be 0 or 1\n");
                        myexit(-1);
                    }
                } else if (strcmp(long_options[option_index].name, "mtu") == 0) {
                    sscanf(optarg, "%d", &g_fec_par.mtu);
                    if (g_fec_par.mtu < 100 || g_fec_par.mtu > 2000) {
                        mylog(log_fatal, "fec_mtu should be between 100 and 2000\n");
                        myexit(-1);
                    }
                } else if (strcmp(long_options[option_index].name, "out-addr") == 0) {
                    // has_b = true;
                    mylog(log_debug, "out-addr=%s\n", optarg);
                    out_addr = new address_t();
                    out_addr->from_str(optarg);
                } else if (strcmp(long_options[option_index].name, "out-interface") == 0) {
                    out_interface = new char[strlen(optarg) + 10];
                    sscanf(optarg, "%s\n", out_interface);
                    mylog(log_debug, "out-interface=%s\n", out_interface);
                    if (strlen(out_interface) == 0) {
                        mylog(log_fatal, "out_interface string len=0??\n");
                        myexit(-1);
                    }
                } else if (strcmp(long_options[option_index].name, "timeout") == 0) {
                    sscanf(optarg, "%d", &g_fec_par.timeout);
                    if (g_fec_par.timeout < 0 || g_fec_par.timeout > 1000) {
                        mylog(log_fatal, "fec_pending_time should be between 0 and 1000(1s)\n");
                        myexit(-1);
                    }
                    g_fec_par.timeout *= 1000;
                } else if (strcmp(long_options[option_index].name, "debug-fec-enc") == 0) {
                    debug_fec_enc = 1;
                    mylog(log_info, "debug_fec_enc enabled\n");
                } else if (strcmp(long_options[option_index].name, "debug-fec-dec") == 0) {
                    debug_fec_dec = 1;
                    mylog(log_info, "debug_fec_dec enabled\n");
                } else if (strcmp(long_options[option_index].name, "fifo") == 0) {
                    sscanf(optarg, "%s", fifo_file);

                    mylog(log_info, "fifo_file =%s \n", fifo_file);
                } else if (strcmp(long_options[option_index].name, "mgmt-sock") == 0) {
#if defined(__linux__)
                    if (strlen(optarg) == 0) {
                        mylog(log_fatal, "--mgmt-sock needs a path\n");
                        myexit(-1);
                    }
                    if (strlen(optarg) > (size_t)mgmt_sock_path_max) {
                        mylog(log_fatal, "--mgmt-sock path is too long (max %d bytes)\n", mgmt_sock_path_max);
                        myexit(-1);
                    }
                    strcpy(mgmt_sock_file, optarg);
                    mylog(log_info, "mgmt_sock_file =%s \n", mgmt_sock_file);
#else
                    mylog(log_fatal, "--mgmt-sock is only supported on Linux\n");
                    myexit(-1);
#endif
                } else if (strcmp(long_options[option_index].name, "listen-address") == 0) {
                    has_listen_address = 1;
                    parse_ip_option("listen-address", optarg, listen_ips);
                } else if (strcmp(long_options[option_index].name, "listen-port") == 0) {
                    has_listen_port = 1;
                    parse_port_option("listen-port", optarg, listen_ports, listen_port_used);
                } else if (strcmp(long_options[option_index].name, "server-address") == 0) {
                    has_server_address = 1;
                    parse_ip_option("server-address", optarg, server_ips);
                } else if (strcmp(long_options[option_index].name, "server-port") == 0) {
                    has_server_port = 1;
                    parse_port_option("server-port", optarg, server_ports, server_port_used);
                } else if (strcmp(long_options[option_index].name, "connections") == 0) {
                    has_pool_option = 1;
                    parse_number_option("connections", optarg, 1, max_slot_num, pool_size);
                } else if (strcmp(long_options[option_index].name, "conn-lifetime") == 0) {
                    has_pool_option = 1;
                    parse_seconds_range("conn-lifetime", optarg, 5, 7 * 24 * 3600, conn_lifetime_min, conn_lifetime_max);
                } else if (strcmp(long_options[option_index].name, "probe-wait") == 0) {
                    has_probe_option = 1;
                    parse_seconds_range("probe-wait", optarg, 1, 60, probe_wait_min, probe_wait_max);
                } else if (strcmp(long_options[option_index].name, "probe-interval") == 0) {
                    has_probe_option = 1;
                    parse_number_option("probe-interval", optarg, 100, 5000, probe_interval);
                } else if (strcmp(long_options[option_index].name, "probe-count") == 0) {
                    has_probe_option = 1;
                    parse_number_option("probe-count", optarg, 1, 20, probe_count);
                } else if (strcmp(long_options[option_index].name, "confirm-window") == 0) {
                    has_confirm_window = 1;
                    parse_number_option("confirm-window", optarg, 1, 60, confirm_window);
                } else if (strcmp(long_options[option_index].name, "keep-reconnect") == 0) {
                    keep_reconnect = 1;
                    mylog(log_info, "keep_reconnect enabled\n");
                } else if (strcmp(long_options[option_index].name, "manual-set-tun") == 0) {
                    manual_set_tun = 1;
                    mylog(log_info, "manual_set_tun enabled\n");
                } else if (strcmp(long_options[option_index].name, "persist-tun") == 0) {
                    persist_tun = 1;
                    mylog(log_info, "persist_tun enabled\n");
                // } else if (strcmp(long_options[option_index].name, "sub-net") == 0) {
                //     sscanf(optarg, "%s", sub_net);
                //     mylog(log_info, "sub_net %s\n", sub_net);
                } else if (strcmp(long_options[option_index].name, "local-address") == 0) {
                    sscanf(optarg, "%s", local_address);
                    mylog(log_info, "local_address=%s\n", local_address);
                } else if (strcmp(long_options[option_index].name, "remote-address") == 0) {
                    sscanf(optarg, "%s", remote_address);
                    mylog(log_info, "remote_address=%s\n", remote_address);
                } else if (strcmp(long_options[option_index].name, "tun-dev") == 0) {
                    sscanf(optarg, "%s", tun_dev);
                    mylog(log_info, "tun_dev=%s\n", tun_dev);

                } else if (strcmp(long_options[option_index].name, "tun-mtu") == 0) {
                    sscanf(optarg, "%d", &tun_mtu);
                    mylog(log_warn, "changed tun_mtu,tun_mtu=%d\n", tun_mtu);
                } else if (strcmp(long_options[option_index].name, "header-overhead") == 0) {
                    sscanf(optarg, "%d", &header_overhead);
                    mylog(log_warn, "changed header_overhead,header_overhead=%d\n", header_overhead);
                } else if (strcmp(long_options[option_index].name, "mssfix") == 0) {
                    sscanf(optarg, "%d", &mssfix);
                    mylog(log_warn, "mssfix=%d\n", mssfix);
                } else {
                    mylog(log_fatal, "unknown option\n");
                    myexit(-1);
                }
                break;
            default:
                mylog(log_fatal, "unknown option <%x>", opt);
                myexit(-1);
        }
    }

    if (is_client == 0 && is_server == 0) {
        mylog(log_fatal, "-s -c hasn't been set\n");
        myexit(-1);
    }
    if (is_client == 1 && is_server == 1) {
        mylog(log_fatal, "-s -c can't be both set\n");
        myexit(-1);
    }
    if (is_client == 1) {
        program_mode = client_mode;
    } else {
        program_mode = server_mode;
    }

    // checked after the loop, so the order of the options does not matter
    if ((has_listen_address || has_listen_port) && program_mode != server_mode) {
        mylog(log_fatal, "--listen-address and --listen-port are only valid with -s\n");
        myexit(-1);
    }
    if (has_listen_address != has_listen_port) {
        mylog(log_fatal, "--listen-address and --listen-port must be used together\n");
        myexit(-1);
    }
    if ((has_server_address || has_server_port || has_pool_option) && program_mode != client_mode) {
        mylog(log_fatal, "--server-address, --server-port, --connections and --conn-lifetime are only valid with -c\n");
        myexit(-1);
    }
    if (has_probe_option && program_mode != client_mode) {
        mylog(log_fatal, "--probe-wait, --probe-interval and --probe-count are only valid with -c\n");
        myexit(-1);
    }
    if (has_confirm_window && program_mode != server_mode) {
        mylog(log_fatal, "--confirm-window is only valid with -s\n");
        myexit(-1);
    }
    if (probe_count * probe_interval < 1000) {
        mylog(log_warn, "a connection fails if its probes are not answered within %d ms, slow or lossy links may need more\n", probe_count * probe_interval);
    }
    if (has_server_address != has_server_port) {
        mylog(log_fatal, "--server-address and --server-port must be used together\n");
        myexit(-1);
    }
    int use_server_options = has_server_address && has_server_port;
    int r_given = !no_r;
    if (use_server_options)
        no_r = 0;  // -r is optional when both options are given
    int use_listen_options = has_listen_address && has_listen_port;
    int l_given = !no_l;

    if (working_mode == tunnel_mode) {
        if (use_listen_options)
            no_l = 0;  // -l is optional when both options are given
        if (no_l)
            mylog(log_fatal, "error: -l not found\n");
        if (no_r)
            mylog(log_fatal, "error: -r not found\n");
        if (no_l || no_r)
            myexit(-1);
    } else if (working_mode == tun_dev_mode) {
        if (program_mode == client_mode && no_r) {
            mylog(log_fatal, "error: -r not found\n");
            myexit(-1);
        } else if (program_mode == server_mode && no_l) {
            mylog(log_fatal, "error: -l not found\n");
            myexit(-1);
        }
    }

    listen_addr_list.clear();
    if (use_listen_options) {
        // a wildcard and a specific ip of the same family would collide on every port
        for (int family_idx = 0; family_idx < 2; family_idx++) {
            u32_t family = family_idx == 0 ? AF_INET : AF_INET6;
            int wildcard = -1, specific = -1;
            for (size_t i = 0; i < listen_ips.size(); i++) {
                if (listen_ips[i].get_type() != family) continue;
                if (is_wildcard_ip(listen_ips[i])) {
                    if (wildcard < 0) wildcard = (int)i;
                } else {
                    if (specific < 0) specific = (int)i;
                }
            }
            if (wildcard >= 0 && specific >= 0) {
                char w[max_addr_len], sp[max_addr_len];
                ip_to_str(listen_ips[wildcard], w);
                ip_to_str(listen_ips[specific], sp);
                mylog(log_fatal, "--listen-address %s cannot be combined with %s\n", w, sp);
                myexit(-1);
            }
        }

        u64_t n = (u64_t)listen_ips.size() * (u64_t)listen_ports.size();
        if (n > (u64_t)max_listen_addr_num) {
            mylog(log_fatal, "too many listen addresses: %llu (max %d)\n", (unsigned long long)n, max_listen_addr_num);
            myexit(-1);
        }

        if (l_given) {
            mylog(log_info, "-l %s ignored, using --listen-address/--listen-port\n", local_addr.get_str());
        }

        for (size_t i = 0; i < listen_ips.size(); i++) {
            for (size_t j = 0; j < listen_ports.size(); j++) {
                address_t a = listen_ips[i];
                a.set_port(listen_ports[j]);
                listen_addr_list.push_back(a);
            }
        }
        listen_addr_from_options = 1;
    } else if (program_mode == server_mode) {
        listen_addr_list.push_back(local_addr);
    }

    if (program_mode == client_mode) {
        server_addr_list.clear();
        if (use_server_options) {
            u64_t n = (u64_t)server_ips.size() * (u64_t)server_ports.size();
            if (n > (u64_t)max_server_addr_num) {
                mylog(log_fatal, "too many server addresses: %llu (max %d)\n", (unsigned long long)n, max_server_addr_num);
                myexit(-1);
            }
            if (r_given) {
                mylog(log_info, "-r %s ignored, using --server-address/--server-port\n", remote_addr.get_str());
            }
            for (size_t i = 0; i < server_ips.size(); i++) {
                if (is_wildcard_ip(server_ips[i])) {
                    mylog(log_fatal, "--server-address must not be a wildcard address\n");
                    myexit(-1);
                }
                for (size_t j = 0; j < server_ports.size(); j++) {
                    address_t a = server_ips[i];
                    a.set_port(server_ports[j]);
                    server_addr_list.push_back(a);
                }
            }
        } else {
            server_addr_list.push_back(remote_addr);
        }
        if (out_addr) {
            for (size_t i = 0; i < server_addr_list.size(); i++) {
                if (server_addr_list[i].get_type() != out_addr->get_type()) {
                    mylog(log_fatal, "--out-addr and the server address must both be IPv4 or both be IPv6\n");
                    myexit(-1);
                }
            }
            if (out_addr->get_port() != 0 && (pool_size > 1 || conn_lifetime_max != 0)) {
                mylog(log_fatal, "--out-addr with a fixed port cannot be used with --connections above 1 or --conn-lifetime, use port 0\n");
                myexit(-1);
            }
        }
    }
    if (key_string[0] == 0 || disable_xor) {
        mylog(log_warn, "no -k given: anyone who sees the packets can read and forge the session id\n");
    }

    int ret = g_fec_par.rs_from_str(rs_par_str);
    if (ret != 0) {
        mylog(log_fatal, "failed to parse [%s]\n", rs_par_str);
        myexit(-1);
    }

    if (pool_size > 1) {
        // the packets of a group go to the connections in turn, check that losing one connection can be repaired
        int x = 0, y = 0;
        for (int i = 0; i < g_fec_par.rs_cnt && !disable_fec; i++) {
            x = g_fec_par.rs_par[i].x;
            y = g_fec_par.rs_par[i].y;
            if (round_up_div(x + y, pool_size) > y) break;
            x = 0;
        }
        if (disable_fec)
            mylog(log_warn, "FEC is disabled: if one of the %d connections fails, its packets are lost until it is replaced\n", pool_size);
        else if (x != 0)
            mylog(log_warn, "FEC %d:%d cannot repair the loss of one of %d connections, use more redundancy or connections\n", x, y, pool_size);
    }

    print_parameter();
}
