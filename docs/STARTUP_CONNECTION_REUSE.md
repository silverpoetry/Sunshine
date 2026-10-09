# Startup connection lifecycle

Encrypted RTSP startup supports an explicit version 1 opt-in. The client sends
`X-SS-Persistent-RTSP: 1` in its first OPTIONS request. Sunshine acknowledges
the same header only for authenticated, encrypted RTSP. Both endpoints then
reuse that socket for DESCRIBE, SETUP and ANNOUNCE. PLAY ends the handshake
and closes the socket. Legacy and plaintext clients keep their original
one-request-per-connection behavior.

Responses remain framed and authenticated using the existing AES-GCM format.
Each request has a 15-second receive deadline. A reused socket accepts at most
32 requests and closes on unsupported commands, protocol errors, invalid frame
lengths or send failures. Clients must not replay state-changing requests after
an ambiguous transport failure.

Explicit cancellation clears pending launches as well as active streams.
Sockets retaining a canceled or expired launch cannot start a stream. Pending
launch timers run on the RTSP I/O context; publication, cancellation and expiry
are serialized, and expiry callbacks check the launch ID before discarding it.
This prevents an old timer from removing a replacement launch.

GameStream HTTPS advertises `TlsSessionResumption=1` only after configuring a
listener-scoped OpenSSL session ID context for mutual TLS. Clients may retain
their SSLContext after reading this capability in an authenticated serverinfo
response. Older hosts keep the fresh-context behavior. Changing a pinned
certificate invalidates the capability and session cache. Sunshine still
validates the paired client and its enabled status on each TLS connection,
including resumed connections.

The RTSP lifetime policy is covered by `RtspConnection` tests. Interoperability
validation should additionally cover TLS 1.2/1.3 resumption, a complete native
client startup on one TCP socket, old-client closure, fragmented encrypted
requests, malformed lengths, cancellation/relaunch and idle deadlines.
