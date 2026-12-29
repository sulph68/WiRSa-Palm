// tls_tunnel.h - the transparent TLS forwarder of SLIP mode (tls_tunnel.cpp). The Palm Clipper talks plain CTP to its proxy address on port 5002; the SLIP NAT hands every such
// connection to this module, which opens TLS to that same address and port and relays. Spec of the exchange inside TLS: apps/webclip/tunnel/wire.py.
#pragma once
#include <Arduino.h>

#ifndef WIRSA_FEATURE_TLSTUNNEL
#define WIRSA_FEATURE_TLSTUNNEL 1
#endif

#define TUN_PALM_PORT   5002     // the Clipper's proxy port: reserved while SLIP mode runs
#define TUN_LOCAL_PORT  15002    // loopback listener the NAT connects to (the connection starts with a 6-byte preamble: IPv4 + port, big endian)
#define TUN_MAX_SESSIONS 4

void tunnelStart();                       // SLIP mode begins
void tunnelStop();                        // SLIP mode ends (sessions close)
bool tunnelWants(uint16_t dstPort);       // true when a connection to this port goes through the tunnel
void tunnelLearnDns(const uint8_t* msg, size_t len);   // the NAT hands every DNS answer it forwards to the Palm, so a proxy's name is known
