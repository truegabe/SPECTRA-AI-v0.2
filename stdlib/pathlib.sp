# stdlib/pathlib.sp -- Path manipulation for SPECTRA
import os
import bytes

func path_exists(p):
    raw = bytes.read_file(p)
    if raw != null:
        return true
    # Try as directory by listing parent
    return false

func path_sep():
    # Detect Windows vs Unix
    cwd = os.getcwd()
    if cwd.find("\\") >= 0:
        return "\\"
    return "/"

func basename(p):
    sep = "/"
    p2 = p.replace("\\", "/")
    pos = -1
    i = 0
    while i < len(p2):
        if p2.sub(i, i+1) == "/":
            pos = i
        i = i + 1
    if pos < 0:
        return p2
    return p2.sub(pos + 1)

func dirname(p):
    p2 = p.replace("\\", "/")
    pos = -1
    i = 0
    while i < len(p2):
        if p2.sub(i, i+1) == "/":
            pos = i
        i = i + 1
    if pos < 0:
        return "."
    if pos == 0:
        return "/"
    return p2.sub(0, pos)

func ext(p):
    b = basename(p)
    pos = -1
    i = 0
    while i < len(b):
        if b.sub(i, i+1) == ".":
            pos = i
        i = i + 1
    if pos < 0:
        return ""
    return b.sub(pos)

func stem(p):
    b = basename(p)
    pos = -1
    i = 0
    while i < len(b):
        if b.sub(i, i+1) == ".":
            pos = i
        i = i + 1
    if pos < 0:
        return b
    return b.sub(0, pos)

func path_join(a, b):
    a2 = a.replace("\\", "/")
    b2 = b.replace("\\", "/")
    # Strip trailing slash from a
    while len(a2) > 1 and a2.sub(len(a2)-1) == "/":
        a2 = a2.sub(0, len(a2)-1)
    # Strip leading slash from b
    while len(b2) > 0 and b2.sub(0,1) == "/":
        b2 = b2.sub(1)
    return a2 + "/" + b2

func split_path(p):
    result = {}
    result.set("dir", dirname(p))
    result.set("base", basename(p))
    result.set("stem", stem(p))
    result.set("ext", ext(p))
    return result

func is_absolute(p):
    if len(p) == 0:
        return false
    c = p.sub(0, 1)
    if c == "/":
        return true
    if len(p) >= 2 and p.sub(1, 2) == ":":
        return true
    return false

func normalize(p):
    p2 = p.replace("\\", "/")
    parts = p2.split("/")
    result = []
    for part in parts:
        if part == "..":
            if len(result) > 0:
                result.pop()
        else:
            if part != "." and len(part) > 0:
                result.append(part)
    if len(result) == 0:
        return "."
    joined = result[0]
    i = 1
    while i < len(result):
        joined = joined + "/" + result[i]
        i = i + 1
    if p2.sub(0, 1) == "/":
        joined = "/" + joined
    return joined

func read_text(p):
    raw = bytes.read_file(p)
    if raw == null:
        return null
    return bytes.to_str(raw)

func write_text(p, content):
    bytes.write_file(p, bytes.from_str(content))

func file_size(p):
    raw = bytes.read_file(p)
    if raw == null:
        return -1
    return bytes.blen(raw)

func list_files(dir_path):
    return os.listdir(dir_path)
