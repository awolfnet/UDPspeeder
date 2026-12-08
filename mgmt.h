/*
 * mgmt.h
 *
 * Local management endpoint (Unix domain socket, Linux only), used by speederctl.
 * See userstory/client-management-cli.md and implementation-plan/client-management-cli.md.
 */

#ifndef MGMT_H_
#define MGMT_H_

struct ev_loop;

const int mgmt_sock_path_max = 107;  // sizeof(sockaddr_un::sun_path) - 1 on Linux

extern char mgmt_sock_file[mgmt_sock_path_max + 1];  // empty = disabled

void mgmt_init(struct ev_loop *loop);  // no-op if disabled or not on Linux
void mgmt_cleanup();                   // unlinks the socket file only if this process created it; safe to call twice

#endif /* MGMT_H_ */
