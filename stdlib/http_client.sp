# stdlib/http_client.sp -- HTTP client for SPECTRA
# Built on the net module (TCP). Supports GET and POST.
#
# get(host, port, path)               -> response body string or null
# post(host, port, path, body)        -> response body string or null
# get_url(url)                        -> response body (parses URL)
# post_url(url, body, content_type)   -> response body (parses URL)
# parse_url(url)                      -> {scheme, host, port, path}
# response_body(raw)                  -> extract body from raw HTTP response

import net

func _send_all(client, data):
    CHUNK = 4096
    offset = 0
    n = len(data)
    while offset < n:
        end = offset + CHUNK
        if end > n:
            end = n
        net.send(client, data.sub(offset, end))
        offset = end

func _recv_all(client):
    resp = ""
    chunk = net.recv(client, 8192)
    while chunk != null and len(chunk) > 0:
        resp = resp + chunk
        chunk = net.recv(client, 8192)
    return resp

func response_body(raw):
    if raw == null:
        return null
    sep = raw.find("\r\n\r\n")
    if sep >= 0:
        return raw.sub(sep + 4)
    sep2 = raw.find("\n\n")
    if sep2 >= 0:
        return raw.sub(sep2 + 2)
    return raw

func response_status(raw):
    if raw == null:
        return 0
    # "HTTP/1.x NNN ..."
    sp1 = raw.find(" ")
    if sp1 < 0:
        return 0
    sp2 = raw.find(" ", sp1 + 1)
    if sp2 < 0:
        return toint(raw.sub(sp1 + 1))
    return toint(raw.sub(sp1 + 1, sp2))

func get(host, port, path):
    req = "GET " + path + " HTTP/1.0\r\nHost: " + host + ":" + tostr(port) + "\r\nConnection: close\r\n\r\n"
    client = net.connect(host, port)
    if client == null:
        return null
    _send_all(client, req)
    raw = _recv_all(client)
    net.close(client)
    return response_body(raw)

func post(host, port, path, body):
    req = "POST " + path + " HTTP/1.0\r\nHost: " + host + ":" + tostr(port) + "\r\nContent-Type: application/x-www-form-urlencoded\r\nContent-Length: " + tostr(len(body)) + "\r\nConnection: close\r\n\r\n" + body
    client = net.connect(host, port)
    if client == null:
        return null
    _send_all(client, req)
    raw = _recv_all(client)
    net.close(client)
    return response_body(raw)

func post_json(host, port, path, json_body):
    req = "POST " + path + " HTTP/1.0\r\nHost: " + host + ":" + tostr(port) + "\r\nContent-Type: application/json\r\nContent-Length: " + tostr(len(json_body)) + "\r\nConnection: close\r\n\r\n" + json_body
    client = net.connect(host, port)
    if client == null:
        return null
    _send_all(client, req)
    raw = _recv_all(client)
    net.close(client)
    return response_body(raw)

func parse_url(url):
    result = {}
    result.set("scheme", "http")
    result.set("host", "")
    result.set("port", 80)
    result.set("path", "/")
    s = url
    # Strip scheme
    if s.find("http://") == 0:
        s = s.sub(7)
        result["scheme"] = "http"
    if s.find("https://") == 0:
        s = s.sub(8)
        result["scheme"] = "https"
        result["port"] = 443
    # Find path
    slash = s.find("/")
    host_part = s
    if slash >= 0:
        result["path"] = s.sub(slash)
        host_part = s.sub(0, slash)
    # Find port in host
    colon = host_part.find(":")
    if colon >= 0:
        result["host"] = host_part.sub(0, colon)
        result["port"] = toint(host_part.sub(colon + 1))
    else:
        result["host"] = host_part
    return result

func get_url(url):
    p = parse_url(url)
    return get(p["host"], p["port"], p["path"])

func post_url(url, body, content_type):
    p = parse_url(url)
    req = "POST " + p["path"] + " HTTP/1.0\r\nHost: " + p["host"] + ":" + tostr(p["port"]) + "\r\nContent-Type: " + content_type + "\r\nContent-Length: " + tostr(len(body)) + "\r\nConnection: close\r\n\r\n" + body
    client = net.connect(p["host"], p["port"])
    if client == null:
        return null
    _send_all(client, req)
    raw = _recv_all(client)
    net.close(client)
    return response_body(raw)
