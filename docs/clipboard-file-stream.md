# Continuous clipboard file downloads

Host-to-client file contents use one authenticated HTTPS response per file. The
old `?offset=...&length=...` download endpoint is removed. Both custom clients and
Sunshine must be updated together. Pairing, GameStream control/video/audio, and
ordinary clipboard negotiation used by official clients are unchanged.

## Protocol

The existing pull/offer and manifest operations authorize a transfer for one
active clipboard origin. After validating the manifest, request:

```
GET /api/v2/clipboard/files/{transfer-id}/{file-index}/content
X-Clipboard-Origin: {active-origin}
If-Match: "{transfer-id}:{file-index}"
Accept-Encoding: identity
```

The full response is `200 application/octet-stream` with an exact Content-Length,
ETag, `X-Clipboard-File-Size`, `Accept-Ranges: bytes`, and `Cache-Control: no-store,
no-transform`. A single `Range: bytes=N-`, closed range, or suffix range returns
206 and Content-Range. Invalid, multiple, or unsatisfiable ranges return 416 with
`Content-Range: bytes */SIZE`. If-Range and If-Match use the transfer version tag.
An empty file is a successful 200 with length zero. Clients reject unexpected
status, file size, version, encoding, range or length.

Content integrity is provided by authenticated TLS and strict HTTP framing;
there is no per-block hash in response headers and no whole-file prehash. The
manifest retains its SHA-256 check. A received prefix is never reported as a
complete file. This is a transport integrity guarantee, not a checksum of the
destination storage after writing.

## Server lifetime and backpressure

Each response opens a source once and seeks on that handle. Opening compares the
source with its manifest snapshot. On Windows the handle permits read sharing
only, preventing concurrent writers and deletion while the response is active.
Reads validate opened-handle metadata and session/source revocation; a failure
aborts the connection rather than completing a partial response. Other platforms
check opened-file metadata; they do not impose a mandatory writer lock.

Disk work runs on the file worker pool, outside the HTTPS event loop. The sender
reads 256 KiB at a time and schedules the next read after an asynchronous send
completes. This is socket backpressure, not an application request/acknowledgement
round trip. Memory does not grow with file length. At most four opened streams
per origin and sixteen globally are admitted. The response has a refreshed
60-second inactivity deadline, not a maximum duration for the whole download.
Cancellation, disconnect, source release and shutdown release the file handle.

The bundled Simple-Web-Server Response exposes executor-safe timeout refresh and
abort operations. This submodule change must be shipped with the server source.

## Clients

Android uses a dedicated pooled transport with a stable mutual-TLS context and
no redirects. Management/GFE compatibility settings are separate. A 256 KiB
buffer copies each response directly into the existing SAF staging destination.
Only complete downloads are renamed into their final names. Cancellation or
write/network failure cleans up the staged transfer. UI progress is throttled to
100 ms rather than posted for every socket read. A failed Android transfer is
reported and can be started again; it does not persist an on-disk resume index.

Qt uses an independent network worker for each opened virtual file stream. Its
network manager survives seeks and is always accessed on its owning thread.
The 2 MiB producer/consumer queue decouples Explorer's small IStream reads from
network requests; the reply's own buffer is capped at 1 MiB. Sequential reads
consume one response. Seeking cancels the obsolete response and opens a Range
response on demand; clones have independent cursors. Cancellation wakes both
readers and producers. The final read waits for HTTP completion validation.

## Verification

Server tests cover source identity/size checks, empty files, handle budgets,
Windows writer exclusion, seek, revocation, range parsing, persistent HTTP
responses, and truncated sends. Qt tests exercise real HTTP headers, range
validation, fragmentation, truncation, inactivity/cancellation, small sequential
reads, bounded buffering, seeking and independent clones. Android tests cover
bounded streaming, short/oversized responses, empty files, cancellation and disk
failure; release builds also run existing TLS and app regression tests.

For throughput comparisons, use the same source, client and route for both this
endpoint and ordinary HTTPS. Record first-byte time, response count, connection
count, received bytes/time and destination write time. Loopback correctness tests
do not establish throughput on a user's Wi-Fi, Tailscale or FRP route.
