# HTTP/1.1 example

On Linux with POSIX threads, run:

```sh
cd examples/http-server
../../cppm/cppm run -- 8080
```

The server listens only on `127.0.0.1`. Pass port `0` for an automatically
chosen port; the selected port is printed at startup. `GET /` returns a text
message and `GET /health` returns 204. `HEAD` is supported for both routes.

This is a deliberately limited example, not a production server. It accepts
one HTTP/1.1 origin-form request per connection and closes the connection after
the response. It requires exactly one Host header and rejects request bodies
and transfer encodings. Headers are limited to 16 KiB and 100 fields; at most
64 clients are handled concurrently. Socket reads and writes have a five
second inactivity timeout. Connections beyond the limit receive 503. There is
no TLS, keep-alive, routing framework, or graceful shutdown; stop with Ctrl-C.
The example uses only C plus imports; platform headers are encapsulated by the
standard-library modules.

Run the integration tests from the project root with `python3 tests/http_server.py`.
