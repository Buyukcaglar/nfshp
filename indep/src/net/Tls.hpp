#pragma once
// A TLS 1.2 client over a connecting TCP handle (Tcp.hpp), mbedTLS underneath (third_party/mbedtls,
// configured by tls_config.h, Let's Encrypt roots in ca_roots.h). Every call returns at once.
// Adapted from the NFS3 port's src/online/tls.c.
namespace hp2::net {
struct Tls;
Tls* TlsOpen(int handle,const char* host);         // starts the handshake; nullptr on failure
int TlsHandshake(Tls* tls);                         // 1 done, 0 still going, -1 failed (logged)
int TlsSend(Tls* tls,const void* data,int size);    // bytes taken, 0 would block, -1 failed
int TlsReceive(Tls* tls,void* data,int size);       // bytes, 0 nothing yet, -1 closed or failed
void TlsClose(Tls* tls);                            // also closes the TCP handle
void TlsRandom(void* data,int size);                // random bytes (WebSocket masks)
} // namespace hp2::net
