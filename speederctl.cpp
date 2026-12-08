/*
 * speederctl.cpp
 *
 * Command-line tool for the speederv2 management socket (--mgmt-sock). Linux only.
 * Standalone: does not depend on the rest of the project.
 *
 * Sends one request line "<text|json> <command> [<args>...]\n", reads the reply until EOF,
 * and sets the exit status from its first line ("OK" or "ERR <message>").
 */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <string>

static const int exit_ok = 0;
static const int exit_err_reply = 1;
static const int exit_connect = 2;
static const int exit_other = 3;  // usage error, timeout or malformed reply

static const int timeout_sec = 5;

static void usage(FILE *f) {
    fprintf(f,
            "speederctl: manage a running speederv2 server through its management socket\n"
            "\n"
            "usage:\n"
            "    speederctl -S <socket> [--json] <command> [<args>...]\n"
            "    speederctl -h\n"
            "\n"
            "options:\n"
            "    -S <socket>     path given to speederv2 --mgmt-sock (required)\n"
            "    --json          print machine-readable JSON instead of a table\n"
            "    -h, --help      print this help\n"
            "\n"
            "commands:\n"
            "    ping                    check that the management socket is reachable\n"
            "    client list             list all clients (server only)\n"
            "    client show <addr>      show one client, e.g. 203.0.113.7:51820 or [2001:db8::1]:51820\n"
            "    client kill <addr>      disconnect one client and free its sessions at once;\n"
            "                            the address is not blocked, it can connect again\n"
            "\n"
            "RX/TX are seen from the server: RX = received from the client, TX = sent to it.\n"
            "They count original packets; FEC packets on the wire are shown by 'client show'.\n"
            "\n"
            "exit status:\n"
            "    0  success\n"
            "    1  the server rejected the command (message on stderr)\n"
            "    2  cannot connect to the management socket\n"
            "    3  usage error, timeout or malformed reply\n"
            "\n"
            "example:\n"
            "    speederctl -S /run/speederv2.sock client list\n");
}

int main(int argc, char *argv[]) {
    const char *sock_path = 0;
    bool json = false;
    int i = 1;
    for (; i < argc; i++) {
        std::string a = argv[i];
        if (a == "-h" || a == "--help") {
            usage(stdout);
            return exit_ok;
        } else if (a == "--json") {
            json = true;
        } else if (a == "-S") {
            if (i + 1 >= argc) {
                fprintf(stderr, "speederctl: -S needs a socket path\n");
                return exit_other;
            }
            sock_path = argv[++i];
        } else if (a.size() > 1 && a[0] == '-') {
            fprintf(stderr, "speederctl: unknown option %s (try -h)\n", a.c_str());
            return exit_other;
        } else {
            break;  // first command word
        }
    }

    if (sock_path == 0) {
        fprintf(stderr, "speederctl: -S <socket> is required (try -h)\n");
        return exit_other;
    }
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    if (strlen(sock_path) == 0 || strlen(sock_path) > sizeof(sa.sun_path) - 1) {
        fprintf(stderr, "speederctl: socket path must be 1 to %d bytes long\n", (int)sizeof(sa.sun_path) - 1);
        return exit_other;
    }
    strcpy(sa.sun_path, sock_path);

    if (i >= argc) {
        fprintf(stderr, "speederctl: missing command (try -h)\n");
        return exit_other;
    }
    std::string request = json ? "json" : "text";
    for (; i < argc; i++) {
        if (strpbrk(argv[i], "\r\n") != 0) {
            fprintf(stderr, "speederctl: arguments must not contain line breaks\n");
            return exit_other;
        }
        request += " ";
        request += argv[i];
    }
    request += "\n";

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        fprintf(stderr, "speederctl: socket: %s\n", strerror(errno));
        return exit_other;
    }
    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        fprintf(stderr, "speederctl: cannot connect to %s: %s\n", sock_path, strerror(errno));
        fprintf(stderr, "speederctl: is speederv2 running with --mgmt-sock %s ?\n", sock_path);
        return exit_connect;
    }

    struct timeval tv;
    tv.tv_sec = timeout_sec;
    tv.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    // a send error is not fatal yet: the server may already have replied (for example "ERR busy")
    size_t sent = 0;
    while (sent < request.size()) {
        ssize_t n = send(fd, request.data() + sent, request.size() - sent, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        sent += n;
    }

    std::string reply;
    char buf[4096];
    for (;;) {
        ssize_t n = recv(fd, buf, sizeof(buf), 0);
        if (n > 0) {
            reply.append(buf, n);
            continue;
        }
        if (n == 0) break;
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            fprintf(stderr, "speederctl: timed out waiting for a reply from %s\n", sock_path);
            close(fd);
            return exit_other;
        }
        if (errno == ECONNRESET && !reply.empty()) break;
        fprintf(stderr, "speederctl: receive failed: %s\n", strerror(errno));
        close(fd);
        return exit_other;
    }
    close(fd);

    size_t nl = reply.find('\n');
    if (nl == std::string::npos) {
        fprintf(stderr, "speederctl: %s from %s\n", reply.empty() ? "no reply" : "malformed reply", sock_path);
        return exit_other;
    }
    std::string first = reply.substr(0, nl);
    std::string body = reply.substr(nl + 1);
    if (first == "OK") {
        fwrite(body.data(), 1, body.size(), stdout);
        return exit_ok;
    }
    if (first.compare(0, 4, "ERR ") == 0) {
        fprintf(stderr, "speederctl: %s\n", first.c_str() + 4);
        return exit_err_reply;
    }
    fprintf(stderr, "speederctl: malformed reply from %s\n", sock_path);
    return exit_other;
}
