# stdlib/pkg.sp -- Package manager for SPECTRA
# Downloads .sp files from a registry URL and installs them locally.
# Packages are plain .sp files — no compilation needed.
#
# Usage:
#   import pkg
#   pkg.install("relib")           -- downloads relib.sp to stdlib/
#   pkg.require("relib")           -- check installed, error if missing
#   pkg.installed()                -- list installed packages
#   pkg.set_registry(url)          -- set package registry URL
#
# Default registry: looks for packages in a local "registry/" folder
# or fetches from a configured URL.
#
# Package format: a .sp file served at {registry_url}/{name}.sp

import net
import bytes
import os

_PKG_DIR = "stdlib"
_REGISTRY_URL = null    # null = local only
_REGISTRY_HOST = "localhost"
_REGISTRY_PORT = 5410
_REGISTRY_PATH = "/pkg"

func set_registry(host, port, path):
    _REGISTRY_HOST = host
    _REGISTRY_PORT = port
    _REGISTRY_PATH = path

func _pkg_path(name):
    return _PKG_DIR + "/" + name + ".sp"

func installed():
    files = os.listdir(_PKG_DIR)
    result = []
    i = 0
    while i < len(files):
        f = files[i]
        # Check if ends with .sp
        if len(f) > 3 and f.sub(len(f)-3) == ".sp":
            pkg_name = f.sub(0, len(f)-3)
            result.append(pkg_name)
        i = i + 1
    return result

func is_installed(name):
    path = _pkg_path(name)
    raw = bytes.read_file(path)
    return raw != null

func require(name):
    if not is_installed(name):
        print("ERROR: package '" + name + "' is not installed.")
        print("Run: pkg.install(\"" + name + "\")")
        return false
    return true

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

func _fetch_package(name):
    # Try to fetch from registry server
    path = _REGISTRY_PATH + "/" + name + ".sp"
    req = "GET " + path + " HTTP/1.0\r\nHost: " + _REGISTRY_HOST + ":" + tostr(_REGISTRY_PORT) + "\r\nConnection: close\r\n\r\n"
    client = net.connect(_REGISTRY_HOST, _REGISTRY_PORT)
    if client == null:
        return null
    _send_all(client, req)
    raw = _recv_all(client)
    net.close(client)
    sep = raw.find("\r\n\r\n")
    if sep < 0:
        return null
    status_line = raw.sub(0, raw.find("\r\n"))
    body = raw.sub(sep + 4)
    # Check HTTP 200
    if status_line.find("200") < 0:
        return null
    if len(body) == 0:
        return null
    return body

func install(name):
    if is_installed(name):
        print("Package '" + name + "' already installed.")
        return true
    print("Fetching package '" + name + "'...")
    content = _fetch_package(name)
    if content == null:
        print("ERROR: Could not fetch package '" + name + "' from registry.")
        print("Make sure the registry server is running on " + _REGISTRY_HOST + ":" + tostr(_REGISTRY_PORT))
        return false
    # Save to stdlib/
    path = _pkg_path(name)
    bytes.write_file(path, bytes.from_str(content))
    print("Installed: " + path)
    return true

func install_local(name, source_path):
    # Install a package from a local .sp file
    content_raw = bytes.read_file(source_path)
    if content_raw == null:
        print("ERROR: Cannot read " + source_path)
        return false
    path = _pkg_path(name)
    bytes.write_file(path, content_raw)
    print("Installed: " + name + " -> " + path)
    return true

func uninstall(name):
    # We can't delete files in SPECTRA — mark as uninstalled by writing empty
    print("Note: SPECTRA cannot delete files. Package '" + name + "' remains on disk.")
    return false

func info():
    pkgs = installed()
    print("Installed packages (" + tostr(len(pkgs)) + "):")
    i = 0
    while i < len(pkgs):
        print("  " + pkgs[i])
        i = i + 1
