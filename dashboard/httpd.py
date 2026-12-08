"""The dashboard's HTTP server: Werkzeug's base server (already installed
with Flask, so no new dependency) with the limits its development server
lacks (issue #94).

ThreadedWSGIServer, which `make_server(..., threaded=True)` returns, starts
one thread per connection with no limit and no timeout, so one LAN host
holding many slow connections (slowloris) can exhaust the Pi's threads or
memory. BoundedWSGIServer instead:

  - runs at most `max_threads` connections at once. A new connection waits
    up to `queue_wait_s` for a free slot and is then dropped (closed).
  - puts a `timeout_s` socket timeout on every connection, so a client that
    stops sending is cut off instead of holding its slot forever.
  - answers one request per connection (HTTP/1.0). Browsers' idle
    keep-alive connections would otherwise hold slots for the whole
    timeout.

TLS (issue #96): Werkzeug's own ssl_context wraps the *listening* socket,
so the TLS handshake runs inside accept() on the one serving thread, with
no timeout -- a client that connects and never finishes the handshake
stalls the whole server. Here the listening socket stays plain and each
worker thread does its own connection's handshake, under timeout_s.

Dropped connections and connection-level errors (timeouts, resets) are
counted, not logged one by one, so a flood cannot flood the journal either.
__main__.py reports the counters in its heartbeat line.
"""
import ssl
import threading

from werkzeug.serving import BaseWSGIServer, WSGIRequestHandler

MAX_THREADS = 16
TIMEOUT_S = 10.0
QUEUE_WAIT_S = 0.5


class BoundedWSGIServer(BaseWSGIServer):
    multithread = True

    def __init__(self, host: str, port: int, app, *, max_threads: int = MAX_THREADS,
                 timeout_s: float = TIMEOUT_S, queue_wait_s: float = QUEUE_WAIT_S,
                 tls: ssl.SSLContext | None = None):
        # protocol_version must be in the class's own dict: BaseWSGIServer
        # switches any handler without one to HTTP/1.1 when multithreaded.
        handler = type("BoundedHandler", (WSGIRequestHandler,),
                       {"timeout": timeout_s, "protocol_version": "HTTP/1.0"})
        # Binds now. On failure Werkzeug prints the reason (e.g. "Port N is
        # in use") and raises SystemExit(1); __main__.py also catches
        # OSError.
        super().__init__(host, port, app, handler=handler)
        # Set after binding, not passed to Werkzeug (see the docstring). The
        # request handler reads it for wsgi.url_scheme ("https").
        self.ssl_context = tls
        self.timeout_s = timeout_s
        self.queue_wait_s = queue_wait_s
        self._slots = threading.BoundedSemaphore(max_threads)
        self._count_lock = threading.Lock()
        self.dropped = 0        # refused: every slot busy for queue_wait_s
        self.conn_errors = 0    # a connection failed outside the app (timeout, reset, ...)

    def _count(self, name: str) -> None:
        with self._count_lock:
            setattr(self, name, getattr(self, name) + 1)

    def counters(self) -> tuple[int, int]:
        with self._count_lock:
            return self.dropped, self.conn_errors

    def process_request(self, request, client_address) -> None:
        if not self._slots.acquire(timeout=self.queue_wait_s):
            self._count("dropped")
            self.shutdown_request(request)
            return
        try:
            threading.Thread(target=self._work, args=(request, client_address),
                             daemon=True).start()
        except RuntimeError:
            # "can't start new thread" (e.g. the unit's TasksMax reached).
            self._slots.release()
            self._count("dropped")
            self.shutdown_request(request)

    def _work(self, request, client_address) -> None:
        try:
            request.settimeout(self.timeout_s)
            if self.ssl_context is not None:
                # The handshake happens here, under the timeout. wrap_socket
                # detaches `request`, so the wrapped socket replaces it.
                request = self.ssl_context.wrap_socket(request, server_side=True)
            self.finish_request(request, client_address)
        except Exception:
            # The app's own exceptions are handled inside Flask (a 500 and
            # a logged traceback); what reaches here is the connection
            # failing: a timeout, a reset, a client that went away, a
            # failed TLS handshake (e.g. plain HTTP sent to the TLS port).
            self._count("conn_errors")
        finally:
            self.shutdown_request(request)
            self._slots.release()
