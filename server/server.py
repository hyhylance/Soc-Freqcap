"""Loopback HTTP application; terminate TLS at a buffering reverse proxy."""
import argparse
import ipaddress
import os
import re
import sqlite3
import sys
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from threading import BoundedSemaphore

from ai import TOKEN_RESERVATION, ProviderError, clean_json, compact, load_provider, tune_input
from store import ApiError, Store, unauthorized

PREFIX = "/socfreq/v1"
ROUTES = {PREFIX + path: (method, name) for path, method, name in (
    ("/auth/register", "POST", "register"), ("/auth/login", "POST", "login"),
    ("/auth/logout", "POST", "logout"), ("/auth/me", "GET", "me"),
    ("/ai/tune", "POST", "tune"), ("/health", "GET", "health"))}
ROUTES["/health"] = ("GET", "health")
MAX_BODY = 4096
USERNAME = re.compile(r"[A-Za-z0-9_][A-Za-z0-9_.-]{2,31}")
BEARER = re.compile(r"Bearer ([A-Za-z0-9_-]{43})", re.IGNORECASE | re.ASCII)


def credentials(body):
    if type(body) is dict and set(body) == {"username", "password"}:
        name, password = body["username"], body["password"]
        if (type(name) is str and USERNAME.fullmatch(name) and type(password) is str
            and 8 <= len(password) <= 128 and all(c.isprintable() for c in password)
            and len(password.encode("utf-8")) <= 256):
            return name.lower(), password
    raise ApiError(400, "INVALID_CREDENTIAL_FORMAT", "Invalid username or password format.")


class Application:
    def __init__(self, store, provider=None, trust_proxy=False):
        self.store, self.provider, self.trust_proxy = store, provider, trust_proxy
        self.kdf_slots = BoundedSemaphore(4)

    def auth(self, action, peer, body):
        name, password = credentials(body)
        if not self.kdf_slots.acquire(blocking=False):
            raise ApiError(503, "AUTH_BUSY", "Authentication is temporarily busy.", retry=2)
        try:
            self.store.throttle(action, peer, name)
            token, quota = getattr(self.store, action)(name, password)
        finally:
            self.kdf_slots.release()
        return {"token": token, "user": {"username": name}, "quota": quota}

    def tune(self, account, body):
        request_id, payload, fingerprint = tune_input(body)
        provider = self.provider
        lease, saved, quota = self.store.reserve(account, request_id, fingerprint,
                                                  TOKEN_RESERVATION if provider is not None else None)
        if saved is not None:
            return {"recommendation": clean_json(saved), "quota": quota}
        total_tokens = None
        try:
            result, total_tokens = provider.suggest(payload)
            if "context" in payload:
                context = payload["context"]
                result = dict(result, strategy=context["config"]["strategy"], scope="device")
                if "app" in context:
                    result.update(scope="app", target=context["app"]["package"])
            quota = self.store.finish(account, request_id, lease, compact(result), total_tokens)
        except Exception as exc:
            if isinstance(exc, ProviderError):
                total_tokens = exc.total_tokens
            elif total_tokens == 0:
                total_tokens = None  # Only an explicit provider error can certify no send.
            after_release = self.store.release(account, request_id, lease, total_tokens)
            if isinstance(exc, ApiError) and exc.quota is None:
                exc.quota = after_release
            raise
        return {"recommendation": result, "quota": quota}


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    timeout = 6

    def log_message(self, *_):
        pass  # Neither request lines, headers, IPs, nor any request data are logged.

    def version_string(self):
        return "SocFreqcap"

    def reply(self, status, data, *, retry=None, allow=None):
        body = compact(data).encode("utf-8")
        self.close_connection = True
        self.send_response(status)
        self.send_header("Content-Type", "application/json; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.send_header("X-Content-Type-Options", "nosniff")
        self.send_header("Connection", "close")
        if retry is not None:
            self.send_header("Retry-After", str(max(1, retry)))
        if allow:
            self.send_header("Allow", allow)
        if status == 401:
            self.send_header("WWW-Authenticate", "Bearer")
        self.end_headers()
        if self.command != "HEAD":
            self.wfile.write(body)

    def fail(self, error):
        data = {"error": {"code": error.code, "message": error.message}}
        if error.quota is not None:
            data["quota"] = error.quota
        self.reply(error.status, data, retry=error.retry)

    def send_error(self, code, message=None, explain=None):
        self.fail(ApiError(code, "HTTP_ERROR", "Request rejected."))

    def handle_expect_100(self):
        self.fail(ApiError(417, "EXPECTATION_FAILED", "Expect headers are not supported."))
        return False

    def handle(self):
        try:
            self.handle_one_request()
        except OSError:
            pass  # Client timeout, disconnect or broken pipe.

    def __getattr__(self, name):
        if name.startswith("do_"):
            return self.dispatch
        raise AttributeError(name)

    def body_length(self):
        if any(self.headers.get_all(k) for k in ("Transfer-Encoding", "Content-Encoding", "Expect")):
            raise ApiError(400, "UNSUPPORTED_ENCODING", "Request framing or encoding is not supported.")
        lengths = self.headers.get_all("Content-Length", [])
        if not lengths:
            return None
        if len(lengths) != 1 or not re.fullmatch(r"(?:0|[1-9][0-9]{0,9})", lengths[0]):
            raise ApiError(400, "INVALID_CONTENT_LENGTH", "Invalid content length.")
        length = int(lengths[0])
        if length > MAX_BODY:
            raise ApiError(413, "BODY_TOO_LARGE", "Request body is too large.")
        return length

    def json_body(self, length):
        if length is None:
            raise ApiError(411, "LENGTH_REQUIRED", "Content-Length is required.")
        content_types = self.headers.get_all("Content-Type", [])
        if (len(content_types) != 1 or not re.fullmatch(
            r'application/json(?:\s*;\s*charset\s*=\s*(?:utf-8|"utf-8"))?',
            content_types[0], re.IGNORECASE | re.ASCII)):
            raise ApiError(415, "JSON_REQUIRED", "Only UTF-8 application/json is supported.")
        try:
            raw = self.rfile.read(length)
            if len(raw) != length:
                raise ValueError()
            return clean_json(raw)
        except TimeoutError:
            raise ApiError(408, "REQUEST_TIMEOUT", "Request body timed out.") from None
        except (ValueError, RecursionError):
            raise ApiError(400, "INVALID_JSON", "Expected valid UTF-8 JSON.") from None

    def peer(self):
        peer = self.client_address[0]
        if self.server.app.trust_proxy and ipaddress.ip_address(peer).is_loopback:
            addr = self.headers.get_all("X-Real-IP", [])
            try:
                if len(addr) != 1 or "%" in addr[0]:
                    raise ValueError()
                parsed = ipaddress.ip_address(addr[0])
                return (getattr(parsed, "ipv4_mapped", None) or parsed).compressed
            except ValueError:
                raise ApiError(400, "INVALID_CLIENT_IP", "Reverse proxy client address is unavailable.") from None
        return peer

    def dispatch(self):
        try:
            self.route()
        except ApiError as exc:
            self.fail(exc)
        except sqlite3.Error:
            print("SocFreqcap: storage error", file=sys.stderr)
            self.fail(ApiError(503, "STORAGE_UNAVAILABLE", "Service is temporarily unavailable.", retry=3))
        except OSError:
            raise  # Socket errors are handled without attempting a second reply.
        except Exception:
            print("SocFreqcap: internal request error", file=sys.stderr)
            self.fail(ApiError(500, "INTERNAL_ERROR", "Service could not complete the request."))

    def route(self):
        app = self.server.app
        # Match the raw target too: BaseHTTPRequestHandler normalizes a leading double slash.
        if self.path not in ROUTES or self.requestline.split()[1] != self.path:
            raise ApiError(404, "NOT_FOUND", "Route not found.")
        method, action = ROUTES[self.path]
        if self.command != method:
            self.reply(405, {"error": {"code": "METHOD_NOT_ALLOWED", "message": "Method not allowed."}},
                       allow=method)
            return
        length = self.body_length()
        if action in ("health", "me", "logout") and length:
            raise ApiError(400, "UNEXPECTED_BODY", "This route does not accept a request body.")
        if action == "health":
            app.store.ready()
            self.reply(200, {"ok": True})
            return
        if action in ("register", "login"):
            self.reply(201 if action == "register" else 200,
                       app.auth(action, self.peer(), self.json_body(length)))
            return
        values = self.headers.get_all("Authorization", [])
        match = BEARER.fullmatch(values[0]) if len(values) == 1 else None
        if match is None:
            raise unauthorized()
        token = match[1]
        account, username = app.store.authenticate(token)
        if action == "me":
            self.reply(200, {"user": {"username": username}, "quota": app.store.current_quota(account)})
        elif action == "logout":
            app.store.logout(token)
            self.reply(200, {"ok": True})
        else:
            self.reply(200, app.tune(account, self.json_body(length)))


class Server(ThreadingHTTPServer):
    request_queue_size = 64
    daemon_threads = True

    def __init__(self, address, app):
        self.app, self.slots = app, BoundedSemaphore(32)
        super().__init__(address, Handler)

    def process_request(self, request, address):
        if not self.slots.acquire(blocking=False):
            body = b'{"error":{"code":"SERVER_BUSY","message":"Service is busy."}}'
            headers = (b"HTTP/1.1 503 Service Unavailable\r\nConnection: close\r\nRetry-After: 2\r\n"
                       b"Cache-Control: no-store\r\nContent-Type: application/json\r\nContent-Length: "
                       + str(len(body)).encode("ascii") + b"\r\n\r\n")
            try:
                request.settimeout(0.1)
                request.sendall(headers + body)
            except OSError:
                pass
            self.shutdown_request(request)
            return
        try:
            super().process_request(request, address)
        except BaseException:
            self.slots.release()
            raise

    def process_request_thread(self, request, address):
        try:
            super().process_request_thread(request, address)
        finally:
            self.slots.release()

    def handle_error(self, request, address):
        print("SocFreqcap: internal request error", file=sys.stderr)


def main():
    os.umask(0o077)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", type=int, default=8338)
    parser.add_argument("--db", type=Path, default=Path("data/accounts.sqlite3"))
    parser.add_argument("--trust-loopback-proxy", action="store_true", help="Use proxy-overwritten X-Real-IP")
    args = parser.parse_args()
    if not 1 <= args.port <= 65535:
        parser.error("--port must be in 1..65535")
    try:
        provider = load_provider()
        args.db.parent.mkdir(mode=0o700, parents=True, exist_ok=True)
        app = Application(Store(args.db), provider, args.trust_loopback_proxy)
        with Server(("127.0.0.1", args.port), app) as httpd:
            print("SocFreqcap: loopback service ready", flush=True)
            httpd.serve_forever()
    except (OSError, sqlite3.Error, ValueError, RuntimeError):
        print("SocFreqcap: configuration, listening port, or database unavailable", file=sys.stderr)
        return 1
    except KeyboardInterrupt:
        return 0


if __name__ == "__main__":
    sys.exit(main())
