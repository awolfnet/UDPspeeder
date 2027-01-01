#include "common.h"
#include "log.h"

#include "lib/rs.h"
#include "packet.h"
#include "connection.h"
#include "fd_manager.h"
#include "delay_manager.h"
#include "fec_manager.h"
#include "misc.h"
#include "tunnel.h"
//#include "tun_dev.h"
#include "git_version.h"
using namespace std;

static void print_help() {
    char git_version_buf[100] = {0};
    strncpy(git_version_buf, gitversion, 10);

    printf("UDPspeeder V2\n");
    printf("git version: %s    ", git_version_buf);
    printf("build date: %s %s\n", __DATE__, __TIME__);
    printf("repository: https://github.com/wangyu-/UDPspeeder\n");
    printf("\n");
    printf("usage:\n");
    printf("    run as client: ./this_program -c -l local_listen_ip:local_port -r server_ip:server_port  [options]\n");
    printf("    run as client: ./this_program -c -l local_listen_ip:local_port --server-address ip [--server-address ip ...]\n");
    printf("                   --server-port port|from-to [--server-port port|from-to ...]  [options]\n");
    printf("    run as server: ./this_program -s -l server_listen_ip:server_port -r remote_ip:remote_port  [options]\n");
    printf("    run as server: ./this_program -s --listen-address ip [--listen-address ip ...] --listen-port port|from-to\n");
    printf("                   [--listen-port port|from-to ...] -r remote_ip:remote_port  [options]\n");
    printf("\n");
    printf("common options, must be same on both sides:\n");
    printf("    -k,--key              <string>        key to obscure the packets, 32 random hex digits are recommended.\n");
    printf("                                          this is no strong encryption. without it, anyone can read the packets\n");

    printf("main options:\n");
    printf("    -f,--fec              x:y             forward error correction, send y redundant packets for every x packets\n");
    printf("    --timeout             <number>        how long could a packet be held in queue before doing fec, unit: ms, default: 8ms\n");
    printf("    --report              <number>        turn on send/recv report, and set a period for reporting, unit: s\n");
    printf("    --listen-address      <ip>            server only. local IPv4/IPv6 address to listen on, no port, no brackets.\n");
    printf("                                          can be given multiple times. must be used with --listen-port.\n");
    printf("    --listen-port         <port|from-to>  server only. local UDP port or inclusive range (e.g. 5000-5007) to listen on.\n");
    printf("                                          can be given multiple times. must be used with --listen-address.\n");
    printf("                                          the server listens on every address x port combination (max %d);\n", max_listen_addr_num);
    printf("                                          when both options are given, -l is optional and ignored.\n");

    printf("    --server-address      <ip>            client only. IPv4/IPv6 address of the server, no port, no brackets.\n");
    printf("                                          can be given multiple times. must be used with --server-port.\n");
    printf("    --server-port         <port|from-to>  client only. UDP port or inclusive range (e.g. 5000-5099) of the server.\n");
    printf("                                          can be given multiple times. must be used with --server-address.\n");
    printf("                                          connections go to random address x port combinations;\n");
    printf("                                          when both options are given, -r is optional and ignored.\n");
    printf("    --connections         <number>        client only. number of parallel connections to the server, 1-%d, default: 1.\n", max_slot_num);
    printf("                                          the packets of each fec group are spread over all of them.\n");
    printf("    --conn-lifetime       <min>[-<max>]   client only. replace each connection after a random time in this range,\n");
    printf("                                          unit: s, at least 5, e.g. 30-60. the new one has a new source port and a new\n");
    printf("                                          destination. default: no limit, connections are replaced only if they fail.\n");

    printf("advanced options:\n");
    printf("    --probe-wait          <min>[-<max>]   client only. check a connection if data was sent on it and nothing confirmed that it\n");
    printf("                                          works for a random time in this range, unit: s, 1-60, default: 3-7.\n");
    printf("    --probe-interval      <number>        client only. time between two probes of a check, unit: ms, 100-5000, default: 500.\n");
    printf("    --probe-count         <number>        client only. a connection has failed after this many probes without an answer,\n");
    printf("                                          1-20, default: 5.\n");
    printf("    --confirm-window      <number>        server only. tell the client that a connection works if something was received on it\n");
    printf("                                          within this time, unit: s, 1-60, default: 3.\n");
    printf("    --mode                <number>        fec-mode,available values: 0,1; mode 0(default) costs less bandwidth,no mtu problem.\n");
    printf("                                          mode 1 usually introduces less latency, but you have to care about mtu.\n");
    printf("    --mtu                 <number>        mtu. for mode 0, the program will split packet to segment smaller than mtu value.\n");
    printf("                                          for mode 1, no packet will be split, the program just check if the mtu is exceed.\n");
    printf("                                          default value: 1250. you typically shouldn't change this value.\n");
    printf("    -j,--jitter           <number>        simulated jitter. randomly delay first packet for 0~<number> ms, default value: 0.\n");
    printf("                                          do not use if you dont know what it means.\n");
    printf("    -i,--interval         <number>        scatter each fec group to a interval of <number> ms, to defend burst packet loss.\n");
    printf("                                          default value: 0. do not use if you dont know what it means.\n");
    printf("    -f,--fec              x1:y1,x2:y2,..  similar to -f/--fec above,fine-grained fec parameters,may help save bandwidth.\n");
    printf("                                          example: \"-f 1:3,2:4,10:6,20:10\". check repo for details\n");
    printf("    --random-drop         <number>        simulate packet loss, unit: 0.01%%. default value: 0.\n");
    // printf("    --disable-xor         <number>        disable xor\n");

    printf("developer options:\n");
    printf("    --fifo                <string>        use a fifo(named pipe) for sending commands to the running program, so that you\n");
    printf("                                          can change fec encode parameters dynamically, check readme.md in repository for\n");
    printf("                                          supported commands.\n");
    printf("    --mgmt-sock           <path>          open a management socket (Linux only) for speederctl, to show the status\n");
    printf("                                          of a client or server, and list and disconnect clients at runtime. The socket is created with mode 0600.\n");
    printf("    -j ,--jitter          jmin:jmax       similar to -j above, but create jitter randomly between jmin and jmax\n");
    printf("    -i,--interval         imin:imax       similar to -i above, but scatter randomly between imin and imax\n");
    printf("    -q,--queue-len        <number>        fec queue len, only for mode 0, fec will be performed immediately after queue is full.\n");
    printf("                                          default value: 200. \n");
    printf("    --decode-buf          <number>        size of buffer of fec decoder,unit: packet, default: 2000\n");
    //    printf("    --fix-latency         <number>        try to stabilize latency, only for mode 0\n");
    printf("    --delay-capacity      <number>        max number of delayed packets, 0 means unlimited, default: 0\n");
    printf("    --disable-fec         <number>        completely disable fec, turn the program into a normal udp tunnel\n");
    printf("    --sock-buf            <number>        buf size for socket, >=10 and <=10240, unit: kbyte, default: 1024\n");
    printf("    --out-addr            ip:port         force all output packets of '-r' end to go through this address, port 0 for random port.\n");
#ifdef __linux__
    printf("    --out-interface       <string>        force all output packets of '-r' end to go through this interface.\n");
#endif
    printf("log and help options:\n");
    printf("    --log-level           <number>        0: never    1: fatal   2: error   3: warn \n");
    printf("                                          4: info (default)      5: debug   6: trace\n");
    printf("    --log-position                        enable file name, function name, line number in log\n");
    printf("    --disable-color                       disable log color\n");
    printf("    -h,--help                             print this help message\n");

    // printf("common options,these options must be same on both side\n");
}

void sigpipe_cb(struct ev_loop *l, ev_signal *w, int revents) {
    mylog(log_info, "got sigpipe, ignored");
}

void sigterm_cb(struct ev_loop *l, ev_signal *w, int revents) {
    mylog(log_info, "got sigterm, exit");
    myexit(0);
}

void sigint_cb(struct ev_loop *l, ev_signal *w, int revents) {
    mylog(log_info, "got sigint, exit");
    myexit(0);
}

int main(int argc, char *argv[]) {
    working_mode = tunnel_mode;
    init_ws();
    // unit_test();

    struct ev_loop *loop = ev_default_loop(0);
#if !defined(__MINGW32__)
    ev_signal signal_watcher_sigpipe;
    ev_signal_init(&signal_watcher_sigpipe, sigpipe_cb, SIGPIPE);
    ev_signal_start(loop, &signal_watcher_sigpipe);
#else
    enable_log_color = 0;
#endif

    ev_signal signal_watcher_sigterm;
    ev_signal_init(&signal_watcher_sigterm, sigterm_cb, SIGTERM);
    ev_signal_start(loop, &signal_watcher_sigterm);

    ev_signal signal_watcher_sigint;
    ev_signal_init(&signal_watcher_sigint, sigint_cb, SIGINT);
    ev_signal_start(loop, &signal_watcher_sigint);

    assert(sizeof(u64_t) == 8);
    assert(sizeof(i64_t) == 8);
    assert(sizeof(u32_t) == 4);
    assert(sizeof(i32_t) == 4);
    assert(sizeof(u16_t) == 2);
    assert(sizeof(i16_t) == 2);
    dup2(1, 2);  // redirect stderr to stdout
    int i, j, k;

    if (argc == 1) {
        print_help();
        myexit(-1);
    }
    for (i = 0; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            print_help();
            myexit(0);
        }
    }

    process_arg(argc, argv);

    delay_manager.set_capacity(delay_capacity);

    if (strlen(tun_dev) == 0) {
        sprintf(tun_dev, "tun%u", get_fake_random_number() % 1000);
    }

    if (program_mode == client_mode) {
        tunnel_client_event_loop();
    } else {
        tunnel_server_event_loop();
    }

    return 0;
}
