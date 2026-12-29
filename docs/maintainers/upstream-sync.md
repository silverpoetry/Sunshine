# Sunshine upstream sync

Upstream review on 2026-12-29. These checkpoints identify the last revisions
examined for this backport series. Keep the product history and the upstream
review cursor separate. Use the checkpoints for the next incremental review
and keep the outstanding items below on the review list.

| Reference | Revision |
| --- | --- |
| SunshineStream/Sunshine master | [a8168c257e9d](https://github.com/SunshineStream/Sunshine/commit/a8168c257e9de7cde295aae06b893bd998e3fc9f) |
| Stable comparison | v2026.914.233613 at [63d35f702ee9](https://github.com/SunshineStream/Sunshine/commit/63d35f702ee9e362e43263742981836ec0710384) |
| Preview comparison | v2026.1227.43211 at [c3b0557a244d](https://github.com/SunshineStream/Sunshine/commit/c3b0557a244d398f4d3254bf086e66da9083f7ae) |
| Official consumers' common-c pin | [b9260364ceec](https://github.com/moonlight-stream/moonlight-common-c/commit/b9260364ceec3cdf41cd617aab11a7a0bdbdbc6c) |
| common-c master reviewed | [44e770af3c04](https://github.com/moonlight-stream/moonlight-common-c/commit/44e770af3c04c440bca21856785bde3e936bf163) |
| Product base | a36417e75e8feb2f65dd6220df644a4174cbeb1d |
| Sunshine common-c pin | 3f45119d3e05bc138dbd0459e26c8983a55cf715 |

## Selected changes

| Upstream | Local commit | Scope |
| --- | --- | --- |
| #5915 c33f3b46 | 13a1b900 | Replace an abandoned pairing exchange while preserving pending PIN approvals. |
| #5941 7fa08df4 | cdb93186 | Rebind retained controller feedback on a fresh arrival. |
| #5690 1582fffb | 7fc1e6cb | Advertise only probed 10-bit encoder capabilities. |
| #6328 a077ac67 | af3c1a61 | Include the web pairing CSRF token. |
| #6136 aa21069b, #6345 d7ce2bdf | ad7ee9e7 | Apply peer retry bounds separately from inactivity. Retry failed accepts using a fresh socket and a cancellable 100 ms to 2 s backoff. |
| #6164 b7a0b686, #6019 8952d44b | ad7ee9e7 | Bind numeric IPv6 directly and rotate mappings over the actual channel count. |
| #6389 48589269 | bc6c24e2 | Pace continuous audio during endpoint silence. |
| #5893 dfce69b3 | 6e171d8d | End DXGI enumeration on failure. |
| #5818 c69d370c | f0d5c144 | Serialize input per stream with bounded worker turns. |
| common-c 5ec8397, aeba988, 4caba5a | 0dea77ad | Integrate the RTSP parser changes into the host fork. |

Local follow-ups cover reserved invalid DNS names, retry and controller
fixtures, lazy touch and pen device creation (53b2893c), and release of the
shared ENet Windows QoS state after the last client (da76c111). The final
encrypted PLAY response on a negotiated persistent connection waits for
peer closure asynchronously, bounded to two seconds (f5757da5). No extra
request is dispatched. Ordinary clients retain their original close behavior.

## Compatibility and next review

Preserve GameStream ports and the existing opt-in extension negotiation.
Do not collapse simultaneous clients with copied identities into one stream.
Keep the local build dependency pins and review CPM, FP16 capture, display
selection, longer encoder retries, and intra refresh separately. The desktop
client remains a compatibility target.

Run the RTSP, network, input, audio, DXGI, pairing, codec and web PIN tests.
On Windows include both official and customized client libraries, a silent
TLS peer, 100 alternating abandoned and full handshakes, and simultaneous
streams. Measure handles after warm-up and after teardown. Validate driver
and display-specific behavior separately on supported equipment.
