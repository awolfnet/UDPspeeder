/*
 * tunnel.h
 *
 *  Created on: Oct 26, 2017
 *      Author: root
 */

#ifndef TUNNEL_H_
#define TUNNEL_H_

#include "misc.h"
#include "mgmt.h"

int tunnel_client_event_loop();
int tunnel_server_event_loop();

// server only: read-only view of the listen sockets and start time, for speederctl status
struct listen_info_t {
    address_t addr;
    const listen_stat_t *stat;
};
void get_server_status(std::vector<listen_info_t> &listen, time_t &start_wall, u64_t &start_ms);

#endif /* TUNNEL_H_ */
