# stdlib/logging.sp -- Structured logging for SPECTRA
import os
import bytes

_LOG = {}
_LOG.set("level", 1)      # 0=DEBUG 1=INFO 2=WARN 3=ERROR
_LOG.set("file", null)    # null=stdout only
_LOG.set("prefix", "")
_LOG.set("show_time", true)

func _level_name(n):
    if n == 0: return "DEBUG"
    if n == 1: return "INFO"
    if n == 2: return "WARN"
    if n == 3: return "ERROR"
    return "LOG"

func set_level(level_name):
    lo = level_name.lower()
    if lo == "debug": _LOG["level"] = 0
    if lo == "info":  _LOG["level"] = 1
    if lo == "warn":  _LOG["level"] = 2
    if lo == "error": _LOG["level"] = 3

func set_file(path):
    _LOG["file"] = path

func set_prefix(p):
    _LOG["prefix"] = p

func set_show_time(v):
    _LOG["show_time"] = v

func _log(level, msg):
    if level < _LOG["level"]:
        return
    ts = ""
    if _LOG["show_time"]:
        t = toint(os.time())
        ts = "[" + tostr(t) + "] "
    pfx = _LOG["prefix"]
    if len(pfx) > 0:
        pfx = "[" + pfx + "] "
    line = ts + pfx + _level_name(level) + ": " + tostr(msg)
    print(line)
    if _LOG["file"] != null:
        existing = bytes.read_file(_LOG["file"])
        content = ""
        if existing != null:
            content = bytes.to_str(existing)
        bytes.write_file(_LOG["file"], bytes.from_str(content + line + "\n"))

func debug(msg):
    _log(0, msg)

func info(msg):
    _log(1, msg)

func warn(msg):
    _log(2, msg)

func error(msg):
    _log(3, msg)

func log(level_name, msg):
    lo = level_name.lower()
    if lo == "debug": _log(0, msg)
    if lo == "info":  _log(1, msg)
    if lo == "warn":  _log(2, msg)
    if lo == "error": _log(3, msg)

func log_dict(level_name, d, keys):
    parts = []
    for k in keys:
        if d.has(k):
            parts.append(k + "=" + tostr(d[k]))
    msg = ""
    i = 0
    while i < len(parts):
        if i > 0:
            msg = msg + " "
        msg = msg + parts[i]
        i = i + 1
    log(level_name, msg)
