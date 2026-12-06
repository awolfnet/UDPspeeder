# User Story: Peer-to-Peer Policy-Based IP Tunnel Using UDPspeeder2

## 1. User Story

As a network administrator,

I want to establish a bidirectional peer-to-peer IP tunnel between two Linux instances using UDPspeeder2,

So that both instances can forward selected IP traffic between their respective networks based on configurable source and destination subnet policies, similar to an IPsec policy-based site-to-site VPN.

The tunnel must operate as a direct connection between two peers, without requiring a centralized VPN hub or intermediary server.

## 2. Workflow

### 2.1 Peer Roles

The tunnel consists of exactly two peers:

- **Server Peer:** Listens on a configurable UDP port on a public IP address and accepts incoming UDP packets from the client peer.
- **Client Peer:** Initiates communication by sending UDP packets to the server peer's public IP address and configured UDP port.

These roles only describe UDP transport establishment. Both peers must support bidirectional IP packet forwarding after the tunnel is established.

The tunnel is stateless. There is no handshake, no heartbeat, no session expiry and no disconnect detection. Once the first valid packet from the client arrives at the server, the tunnel becomes a peer-to-peer tunnel. The server only needs to remember the client's IP address and UDP port. That endpoint may change at any time because of NAT rebinding or a roaming client, so the server updates it from each valid packet it receives.

The tunnel relies on regular application traffic from the client to keep NAT mappings alive. Deployments with long idle periods may lose server-to-client traffic until the client sends again.

### 2.2 Server Peer

- Listen on a configurable UDP port on its public IP address.
- Accept incoming UDP packets from the designated client peer.
- Identify the client's observed public IP address and UDP source port.
- Update the stored client IP address and UDP port whenever a valid packet arrives from a different endpoint, for example after a NAT rebinding or a roaming client.
- Send outgoing tunnel packets to the associated client endpoint.
- Support bidirectional IP packet forwarding.
- Before the server peer has received an incoming packet from the client and identified its UDP endpoint, packets matching the configured remote traffic selectors must not be forwarded into the tunnel.

### 2.3 Client Peer

- Initiate the tunnel by sending UDP packets to the server peer's public IP address and configured UDP port.
- Keep sending to the configured server endpoint. No reconnect logic is needed because the tunnel is stateless.
- Keep working when the client's own IP address or port changes, for example after NAT rebinding or roaming.
- Support bidirectional IP packet forwarding after tunnel establishment.

### 2.4 Policy-Based Traffic Selection

- Support configurable local and remote subnet definitions on both peers.
- Use source and destination IP addresses to identify interesting traffic.
- Automatically capture packets matching configured traffic selectors.
- Forward matching packets through the peer-to-peer tunnel.
- Support multiple traffic selector entries.
- Support bidirectional traffic matching.
- Ensure non-matching traffic continues through the normal system routing path.

### 2.5 Packet Forwarding

- Encapsulate selected IP packets and transmit them through UDPspeeder2.
- Decapsulate received packets and inject them into the destination Linux network stack.
- Support IP forwarding between the tunnel and local networks.
- Preserve original source and destination IP addresses.
- Ensure return traffic follows the same peer-to-peer tunnel.
- Prevent routing loops and unintended packet recirculation.

### 2.6 Tunnel Management

- Configure server and client roles.
- Configure the remote peer's public IP address and UDP port.
- Configure local and remote traffic selectors.
- Configure tunnel MTU.
- Show the currently learned client endpoint on the server.
- Recover from temporary network interruptions without operator action, by relearning the client endpoint from the next valid packet.

## 3. Implementation Guide

### 3.1 General Implementation Requirements

- Use the existing UDPspeeder2 source code as the implementation foundation.
- Extend the existing codebase to support IP tunneling and policy-based traffic forwarding.
- Reuse existing UDP transport, FEC, packet processing, and network communication components wherever practical.
- Avoid introducing an independent UDP transport implementation or unnecessarily duplicating existing functionality.
- Preserve existing UDPspeeder2 command-line options and functionality.
- Keep new tunnel-related functionality modular and separate from the existing UDPspeeder2 transport logic.
- Follow the existing project's coding conventions, architecture, and build system.

### 3.2 TUN Interface Integration

- Implement a Linux TUN interface for Layer 3 IP packet transmission.
- Support creating, configuring, and removing the TUN interface.
- Capture outgoing IP packets from the TUN interface.
- Encapsulate captured IP packets using the existing UDPspeeder2 transport mechanism.
- Decapsulate received tunnel packets and inject the original IP packets into the TUN interface.
- Preserve original IP headers and payloads.
- Support IPv4 initially, with an architecture that can accommodate IPv6.

### 3.3 Policy Engine

- Implement a traffic selector mechanism based on source and destination CIDRs.
- Support multiple local and remote subnet combinations.
- Match packets against configured traffic selectors.
- Ensure matching packets enter the tunnel.
- Ensure non-matching packets continue through normal Linux networking.
- Support bidirectional traffic matching.
- Avoid capturing UDPspeeder2's own transport packets.

### 3.4 Peer Session Management

- Implement client and server operating modes.
- Allow the client to initiate the UDP transport connection.
- Allow the server to dynamically identify the client using its observed UDP source IP address and port.
- Maintain the active peer endpoint information.
- Ensure outgoing packets are sent to the correct peer endpoint.
- Update the active peer endpoint to the source IP address and port of each valid received packet.
- The tunnel is stateless: there is no session expiry, no heartbeat and no reconnection logic. Once identified, the peer endpoint stays valid until a valid packet arrives from a new endpoint.

### 3.5 Configuration and Command-Line Interface

- Introduce configuration options for server and client modes.
- Configure the local TUN interface name and MTU.
- Configure the remote server IP address and UDP port.
- Configure local and remote traffic selectors.
- Support multiple traffic selector definitions.
- Provide clear validation and error messages for invalid configurations.
- Preserve backward compatibility with existing UDPspeeder2 command-line usage.

### 3.6 Logging and Diagnostics

- Log when the server first learns the client endpoint.
- Log every change of the client endpoint, with the old and new IP address and port.
- Provide tunnel packet transmission and reception statistics.
- Provide traffic selector matching statistics.
- Provide sufficient diagnostic information for troubleshooting without logging sensitive packet contents.

## 4. Acceptance Criteria

- [ ] Exactly two Linux peers participate in each tunnel.
- [ ] Server peer listens on a configurable UDP port.
- [ ] Client peer initiates the connection to the server peer.
- [ ] Both peers support bidirectional packet forwarding.
- [ ] The tunnel operates as a direct peer-to-peer connection.
- [ ] No centralized VPN hub is required.
- [ ] Existing UDPspeeder2 transport functionality is preserved.
- [ ] Linux TUN interface integration is implemented.
- [ ] Source and destination subnet-based traffic selectors are supported.
- [ ] Multiple traffic selector entries are supported.
- [ ] Matching traffic is automatically captured and forwarded through the tunnel.
- [ ] Non-matching traffic follows normal system routing.
- [ ] Original IP addresses are preserved.
- [ ] Return traffic follows the corresponding peer-to-peer tunnel.
- [ ] After the client endpoint is identified, matching traffic is forwarded through the tunnel.
- [ ] The tunnel is stateless: no handshake, heartbeat or session expiry is required.
- [ ] Traffic resumes after a temporary network interruption once the client sends its next valid packet.
- [ ] The server updates the client endpoint after receiving a valid packet from a new IP address or port, such as after NAT rebinding or roaming.
- [ ] Configurable MTU and fragmentation handling are supported.
- [ ] Tunnel sessions are isolated from unrelated peers.
- [ ] Existing UDPspeeder2 functionality remains backward compatible.
- [ ] Implementation documentation and deployment examples are provided.
