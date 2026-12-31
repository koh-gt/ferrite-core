Build and dependencies
----------------------

- `depends` now builds libevent 2.1.13. Its HTTP server, which answers RPC and
  REST requests, reads requests more strictly: it refuses a request that gives
  both a `Content-Length` and a `Transfer-Encoding`, and it drops headers that
  come after a chunked body.
