# httpd.sp — a minimal native HTTP/1.0 server for SPECTRA, written in PURE SPECTRA.
#
# Built on top of the built-in `net` TCP module. No C, no external deps.
#
# Public API
# ----------
#   serve(port, handler)         — accept connections forever (Ctrl+C to stop)
#   serve_once(port, handler)    — accept exactly ONE request, respond, return
#   text_response(s)             — { status:200, body:s, content_type:"text/plain" }
#   html_response(s)             — { status:200, body:s, content_type:"text/html" }
#   json_response(obj)           — { status:200, body:json.stringify(obj),
#                                    content_type:"application/json" }
#
# A `handler` is any SPECTRA function `func(request) -> response`.
#   request  is a map: { method, path, headers (map), body }
#   response is a map: { status (int, default 200),
#                        body (string, default ""),
#                        content_type (string, default "text/plain") }
#
# Example
# -------
#   import httpd
#   func handler(req):
#       return httpd.text_response("you asked for " + req.get("path"))
#   httpd.serve(8080, handler)

import net
import json

# ---------------------------------------------------------------------------
# Response helpers
# ---------------------------------------------------------------------------

func text_response(s):
    r = {}
    r.set("status", 200)
    r.set("body", s)
    r.set("content_type", "text/plain")
    return r

func html_response(s):
    r = {}
    r.set("status", 200)
    r.set("body", s)
    r.set("content_type", "text/html")
    return r

func json_response(obj):
    r = {}
    r.set("status", 200)
    r.set("body", json.stringify(obj))
    r.set("content_type", "application/json")
    return r

# ---------------------------------------------------------------------------
# Request parsing
# ---------------------------------------------------------------------------

# Parse a raw HTTP request string into a request map.
# Returns { method, path, headers (map), body }.
func parse_request(raw):
    req = {}
    req.set("method", "")
    req.set("path", "")
    req.set("headers", {})
    req.set("body", "")

    if raw == null:
        return req
    if raw.len() == 0:
        return req

    # Split headers from body on the blank line.
    sep = raw.find("\r\n\r\n")
    head = raw
    body = ""
    if sep >= 0:
        head = raw.sub(0, sep)
        body = raw.sub(sep + 4)
    else:
        # Tolerate bare-LF clients (no CRLF). Body after "\n\n".
        sep2 = raw.find("\n\n")
        if sep2 >= 0:
            head = raw.sub(0, sep2)
            body = raw.sub(sep2 + 2)
    req.set("body", body)

    # Normalise line endings so we can split uniformly on "\n".
    head = head.replace("\r\n", "\n")
    lines = head.split("\n")
    if lines.len() == 0:
        return req

    # Request line: METHOD PATH HTTP/x.y
    request_line = lines.get(0)
    rl_parts = request_line.split(" ")
    if rl_parts.len() >= 1:
        req.set("method", rl_parts.get(0))
    if rl_parts.len() >= 2:
        req.set("path", rl_parts.get(1))

    # Header lines: "Key: Value"
    headers = {}
    i = 1
    while i < lines.len():
        line = lines.get(i)
        i = i + 1
        if line.len() == 0:
            continue
        ci = line.find(":")
        if ci < 0:
            continue
        key = line.sub(0, ci).strip()
        val = line.sub(ci + 1).strip()
        if key.len() > 0:
            headers.set(key, val)
    req.set("headers", headers)

    return req

# ---------------------------------------------------------------------------
# Response building
# ---------------------------------------------------------------------------

# Pull a field from the handler's response map with a default.
func resp_status(resp):
    if resp == null:
        return 200
    if resp.has("status"):
        return resp.get("status")
    return 200

func resp_body(resp):
    if resp == null:
        return ""
    if resp.has("body"):
        b = resp.get("body")
        if b == null:
            return ""
        return b
    return ""

func resp_content_type(resp):
    if resp == null:
        return "text/plain"
    if resp.has("content_type"):
        ct = resp.get("content_type")
        if ct == null:
            return "text/plain"
        return ct
    return "text/plain"

# Map a status code to its standard reason phrase (best effort; defaults to "OK").
func status_reason(status):
    if status == 200:
        return "OK"
    if status == 201:
        return "Created"
    if status == 204:
        return "No Content"
    if status == 301:
        return "Moved Permanently"
    if status == 302:
        return "Found"
    if status == 400:
        return "Bad Request"
    if status == 401:
        return "Unauthorized"
    if status == 403:
        return "Forbidden"
    if status == 404:
        return "Not Found"
    if status == 405:
        return "Method Not Allowed"
    if status == 500:
        return "Internal Server Error"
    return "OK"

# Build the full HTTP/1.0 response string (head + body) from a response map.
func build_response(resp):
    status = resp_status(resp)
    body = resp_body(resp)
    ct = resp_content_type(resp)
    reason = status_reason(status)
    clen = body.len()

    out = "HTTP/1.0 " + tostr(status) + " " + reason + "\r\n"
    out = out + "Content-Type: " + ct + "\r\n"
    out = out + "Content-Length: " + tostr(clen) + "\r\n"
    out = out + "Connection: close\r\n"
    out = out + "\r\n"
    out = out + body
    return out

# ---------------------------------------------------------------------------
# Connection handling
# ---------------------------------------------------------------------------

# Read one request off a client socket, run the handler, write the response,
# and close the socket. Errors in the handler become a 500 response.
func handle_client(client, handler):
    # Read headers + initial body chunk
    raw = net.recv(client, 8192)
    req = parse_request(raw)

    # Read remaining body if Content-Length indicates more data
    # (handles requests larger than the initial 8192-byte recv)
    headers = req.get("headers")
    body    = req.get("body")
    cl_str  = ""
    if headers.has("content-length"):
        cl_str = headers["content-length"]
    if headers.has("Content-Length"):
        cl_str = headers["Content-Length"]
    if len(cl_str) > 0:
        expected = toint(cl_str)
        while len(body) < expected:
            more = net.recv(client, 8192)
            if more == null:
                break
            if len(more) == 0:
                break
            body = body + more
        req["body"] = body

    resp = null
    try:
        resp = handler(req)
    except e:
        er = {}
        er.set("status", 500)
        er.set("body", "Internal Server Error: " + tostr(e))
        er.set("content_type", "text/plain")
        resp = er

    out = build_response(resp)
    net.send(client, out)
    net.close(client)
    return req

# ---------------------------------------------------------------------------
# Servers
# ---------------------------------------------------------------------------

# Accept exactly one connection, handle it, then close the listening socket
# and return the parsed request map. Intended for tests / one-shot use.
func serve_once(port, handler):
    server = net.listen(port)
    print("httpd: listening on port " + tostr(port) + " (serve_once)")
    client = net.accept(server)
    req = handle_client(client, handler)
    net.close(server)
    return req

# Accept connections forever, handling each in turn. Single-threaded:
# one request is fully served before the next is accepted.
# Press Ctrl+C to stop the server.
func serve(port, handler):
    server = net.listen(port)
    print("httpd: listening on port " + tostr(port) + " (Ctrl+C to stop)")
    loop:
        client = net.accept(server)
        handle_client(client, handler)
