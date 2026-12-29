# Windows stream cancellation and restart regression

The host must continue accepting authenticated requests after a client abandons RTSP startup before sending the audio/video UDP pings. Cancellation must wake both ping queues immediately; it must not wait for `ping_timeout`. Session state and ping deadlines must be initialized before the session is published to the control thread. The restart endpoint must flush an authenticated, CSRF-protected HTTP success response before requesting process shutdown.

`tests/scripts/stream_lifecycle_regression.py` starts a private, loopback-only Sunshine instance on base port 19089 with freshly generated test certificates and credentials. It does not use production pairing state. Windows, Python with `cryptography`, and a usable video encoder are required. Do not run multiple instances of this regression simultaneously.

Build the native Moonlight test client using MSYS2/UCRT64:

```sh
cmake -S tests/scripts/stream-lifecycle-client -B build-stream-lifecycle-client -G Ninja
cmake --build build-stream-lifecycle-client
```

Run each scenario with the built Sunshine and native test client:

```sh
python tests/scripts/stream_lifecycle_regression.py build-release-e-msys2/sunshine.exe --native-client build-stream-lifecycle-client/stream-lifecycle-client.exe --output-dir build-lifecycle-results --scenario cancel
python tests/scripts/stream_lifecycle_regression.py build-release-e-msys2/sunshine.exe --native-client build-stream-lifecycle-client/stream-lifecycle-client.exe --output-dir build-lifecycle-results --scenario restart
python tests/scripts/stream_lifecycle_regression.py build-release-e-msys2/sunshine.exe --native-client build-stream-lifecycle-client/stream-lifecycle-client.exe --output-dir build-lifecycle-results --scenario idle-restart
python tests/scripts/stream_lifecycle_regression.py build-release-e-msys2/sunshine.exe --native-client build-stream-lifecycle-client/stream-lifecycle-client.exe --output-dir build-lifecycle-results --scenario reconnect
python tests/scripts/stream_lifecycle_regression.py build-release-e-msys2/sunshine.exe --native-client build-stream-lifecycle-client/stream-lifecycle-client.exe --output-dir build-lifecycle-results --scenario startup-restart --startup-delay 0.04
```

The native client uses the production Moonlight core and deliberately exits immediately after the RTSP stage. The reconnect scenario alternates abandoned handshakes with complete native stream startup for eight iterations. The startup-restart scenario requests shutdown while the native handshake is starting; vary the startup delay to exercise different stages. A control worker that has already begun cleanup must not leave a late session waiting for its completion signal.

The regression requires cancellation and restart cleanup to finish within two seconds; restart must also return HTTP 200 and exit cleanly. Private test credentials and logs remain under the current user's local application data. JSON results contain timings and the private log directory, never keys or passwords. These tests verify child-process shutdown; installed service relaunch and tray recovery must also be verified on Windows after deployment.

On Windows without the optional Virtual HID broker, its missing named pipe must fail immediately instead of exhausting the pipe retry budget at every license/runtime query. A running or starting broker still receives transient pipe retries, and the connected pipe's service identity and license results remain verified. The broker client unit tests cover absent, stopped, starting, busy and untrusted service cases. Verify full service readiness and tray recreation separately from child-process shutdown latency.
