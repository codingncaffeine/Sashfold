#!/usr/bin/env python3
"""Runs the server programs of a web-platform-tests checkout for the scripted
test runner (tests/WptPrograms.h), which has no network and no server.

    tools/wpt-handlers.py <checkout>

A test's .py file is a function that the suite's server calls with a request
and a response. Here the suite's own classes for the two are used, with the
connection replaced by a buffer: a request comes in on standard input and what
the program wrote goes out on standard output, one after the other.

  request:  u32 length, JSON {method, url, headers, partition}, u32 length, body
  response: u32 length, JSON {status, reason, headers, delay, endless, chunks},
            u32 length, body

(The lengths are little-endian.) A program that sleeps does not hold anything
up: the time it asked for is added up and said, in seconds, as the delay before
its headers and as [delay, length] for each piece of its body, and the runner
lets that much pass on the test's clock. One that would go on for longer than
`patience` is cut off there and said to be endless.

The partition is the test that asks: the server's stash is each test's own.
"""

import email.message
import http.client
import importlib
import io
import json
import os
import struct
import sys
import time
import types

patience = 150.0

checkout = os.path.abspath(sys.argv[1])
served = os.path.join(checkout, "tools", "wptserve", "wptserve")
for package in ("hpack", "hyperframe"):
    sys.path.insert(0, os.path.join(checkout, "tools", "third_party", package, "src"))
sys.path.insert(0, checkout)
# The package's own __init__ starts by loading the server, with its sockets
# and TLS: only the parts below are wanted.
package = types.ModuleType("wptserve")
package.__path__ = [served]
sys.modules["wptserve"] = package

# Whatever a program prints goes to standard error.
answers = sys.stdout.buffer
sys.stdout = sys.stderr

slept = 0.0
real_time = time.time


class Endless(BaseException):
    pass


def sleep(seconds):
    global slept
    slept += max(0.0, float(seconds))
    if slept > patience:
        raise Endless()


time.sleep = sleep
time.time = lambda: real_time() + slept

handlers = importlib.import_module("wptserve.handlers")
requests = importlib.import_module("wptserve.request")
responses = importlib.import_module("wptserve.response")
stashes = importlib.import_module("wptserve.stash")
HTTPException = importlib.import_module("wptserve.utils").HTTPException


class Lock:
    def __enter__(self):
        return self

    def __exit__(self, *_):
        return False

    def acquire(self, *_):
        return True

    def release(self):
        pass


class Stash(stashes.Stash):
    def __init__(self, default_path, data):
        self.default_path = default_path
        self.data = data
        self.lock = Lock()


subdomains = {"": "", "www": "www.", "www1": "www1.", "www2": "www2.",
              "天気の良い日": "xn--n8j6ds53lwwkrqhv28a.", "élève": "xn--lve-6lad."}
hosts = {"": "web-platform.test", "alt": "not-web-platform.test"}
all_domains = {name: {sub: prefix + host for sub, prefix in subdomains.items()} for name, host in hosts.items()}


class Config(dict):
    logging = {"level": "error", "suppress_handler_traceback": True}


config = Config({
    "browser_host": hosts[""],
    "server_host": hosts[""],
    "alternate_hosts": {"alt": hosts["alt"]},
    "domains": all_domains[""],
    "all_domains": all_domains,
    "ports": {"http": [8000, 8001], "http-private": [8002], "http-public": [8003], "https": [8443, 8444], "https-private": [8445],
              "https-public": [8446], "ws": [8880, 8881], "wss": [8888, 8889], "h2": [9000], "webtransport-h3": [11000]},
    "doc_root": checkout,
})


class Buffer:
    """The connection: what is written to it, and when."""

    def __init__(self):
        self.pieces = []

    def write(self, data):
        self.pieces.append((slept, bytes(data)))
        return len(data)

    def flush(self):
        pass

    def close(self):
        pass


class Headers(email.message.Message):
    def getallmatchingheaders(self, name):
        return [f"{key}: {value}" for key, value in self.items() if key.lower() == name.lower()]


class Handler:
    protocol_version = "HTTP/1.1"
    client_address = ("127.0.0.1", 0)
    close_connection = False

    def __init__(self, asked, body, stash):
        scheme, rest = asked["url"].split("://", 1)
        host, _, path = rest.partition("/")
        self.command = asked["method"]
        self.path = "/" + path.partition("#")[0]
        self.headers = Headers()
        self.headers["Host"] = host
        for name, value in asked["headers"]:
            self.headers[name] = value
        if body and "Content-Length" not in self.headers:
            self.headers["Content-Length"] = str(len(body))
        self.raw_requestline = f"{self.command} {self.path} HTTP/1.1\r\n".encode("latin-1", "replace")
        self.rfile = io.BytesIO(body)
        self.wfile = Buffer()
        port = int(host.partition(":")[2] or (443 if scheme == "https" else 80))
        self.server = types.SimpleNamespace(router=types.SimpleNamespace(doc_root=checkout), scheme=scheme, config=config,
                                            server_address=("127.0.0.1", port))
        self.stash = stash

    def version_string(self):
        return "wptserve"

    def date_time_string(self):
        return time.strftime("%a, %d %b %Y %H:%M:%S GMT", time.gmtime(time.time()))


class Server:
    def __init__(self, handler, request):
        self.config = config
        self.stash = Stash(request.url_parts.path, handler.stash)


def raw_response(pieces, endless):
    """What went over the connection, read back into its parts."""
    whole = b"".join(data for _, data in pieces)
    end = whole.find(b"\r\n\r\n")
    if end < 0:
        # Cut off before its headers ended, or nothing at all.
        return {"status": 0, "reason": "", "headers": [], "delay": slept, "endless": endless, "chunks": []}, b""
    lines = whole[:end].split(b"\r\n")
    words = lines[0].split(b" ", 2)
    try:
        status = int(words[1])
    except (IndexError, ValueError):
        status = 0
    headers = []
    for line in lines[1:]:
        name, colon, value = line.partition(b":")
        if colon:
            headers.append([name.decode("latin-1").strip(), value.decode("latin-1").strip()])
    body = whole[end + 4:]
    delay = 0.0
    chunks = []
    at = 0
    for when, data in pieces:
        begins, at = at, at + len(data)
        if begins < end + 4:
            delay = when
        beyond = at - max(begins, end + 4)
        if beyond > 0:
            if chunks and chunks[-1][0] == when:
                chunks[-1][1] += beyond
            else:
                chunks.append([when, beyond])
    if any(name.lower() == "transfer-encoding" and value.lower() == "chunked" for name, value in headers):
        body = unchunked(body)
        chunks = [[chunks[-1][0], len(body)]] if chunks else []
    return {"status": status, "reason": words[2].decode("latin-1") if len(words) > 2 else "", "headers": headers, "delay": delay,
            "endless": endless, "chunks": chunks}, body


def unchunked(body):
    out = b""
    while body:
        size, _, body = body.partition(b"\r\n")
        try:
            length = int(size.split(b";")[0], 16)
        except ValueError:
            break
        if length == 0:
            break
        out += body[:length]
        body = body[length + 2:]
    return out


def answer(asked, body, stash):
    global slept
    slept = 0.0
    handler = Handler(asked, body, stash)
    endless = False
    try:
        request = requests.Request(handler)
        request.server = Server(handler, request)
        response = responses.Response(handler, request)
        try:
            handlers.python_script_handler(request, response)
        except HTTPException as error:
            if os.environ.get("SASHFOLD_WPT_TRACE") and error.__cause__ is not None:
                print(f"    program {asked['url']}: {error.__cause__!r}", file=sys.stderr)
            response.set_error(error.code, error)
        if not response.writer.content_written:
            response.write()
    except Endless:
        endless = True
    except Exception as error:  # the connection ends there, as the server's thread would
        print(f"    program {asked['url']}: {error!r}", file=sys.stderr)
    return raw_response(handler.wfile.pieces, endless)


def take(count):
    data = sys.stdin.buffer.read(count)
    if len(data) != count:
        sys.exit(0)
    return data


def main():
    stash_of = (None, {})
    while True:
        asked = json.loads(take(struct.unpack("<I", take(4))[0]))
        body = take(struct.unpack("<I", take(4))[0])
        if stash_of[0] != asked["partition"]:
            stash_of = (asked["partition"], {})
        head, content = answer(asked, body, stash_of[1])
        text = json.dumps(head).encode()
        answers.write(struct.pack("<I", len(text)) + text + struct.pack("<I", len(content)) + content)
        answers.flush()


main()
