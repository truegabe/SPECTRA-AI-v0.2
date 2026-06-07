# stdlib/config.sp -- Config file parsing for SPECTRA
# load_ini(path)        -> {section: {key: value}} from .ini/.cfg files
# load_env(path)        -> {key: value} from KEY=VALUE files
# load_json_config(path)-> parse JSON config file
# get(cfg, key, default)-> safe getter with default
# get_section(cfg, sec) -> get section dict
# merge(base, override) -> merge two config dicts

import bytes
import os

func _strip(s):
    result = s
    while len(result) > 0:
        c = result.sub(0, 1)
        if c == " " or c == "\t":
            result = result.sub(1)
        else:
            break
    while len(result) > 0:
        c = result.sub(len(result)-1)
        if c == " " or c == "\t" or c == "\r":
            result = result.sub(0, len(result)-1)
        else:
            break
    return result

func load_env(path):
    raw = bytes.read_file(path)
    if raw == null:
        return {}
    text = bytes.to_str(raw)
    result = {}
    for line in text.split("\n"):
        line = _strip(line)
        if len(line) == 0:
            continue
        if line.sub(0, 1) == "#":
            continue
        eq = line.find("=")
        if eq < 0:
            continue
        key = _strip(line.sub(0, eq))
        val = _strip(line.sub(eq + 1))
        # Remove surrounding quotes
        if len(val) >= 2 and val.sub(0,1) == "\"" and val.sub(len(val)-1) == "\"":
            val = val.sub(1, len(val)-1)
        if len(key) > 0:
            result.set(key, val)
    return result

func load_ini(path):
    raw = bytes.read_file(path)
    if raw == null:
        return {}
    text = bytes.to_str(raw)
    result = {}
    current_section = "default"
    result.set(current_section, {})
    for line in text.split("\n"):
        line = _strip(line)
        if len(line) == 0:
            continue
        if line.sub(0, 1) == "#" or line.sub(0, 1) == ";":
            continue
        if line.sub(0, 1) == "[":
            end = line.find("]")
            if end > 0:
                current_section = _strip(line.sub(1, end))
                if not result.has(current_section):
                    result.set(current_section, {})
            continue
        eq = line.find("=")
        if eq < 0:
            continue
        key = _strip(line.sub(0, eq))
        val = _strip(line.sub(eq + 1))
        if len(key) > 0:
            result[current_section].set(key, val)
    return result

func load_json_config(path):
    raw = bytes.read_file(path)
    if raw == null:
        return {}
    import json
    return json.parse(bytes.to_str(raw))

func get(cfg, key, default_val):
    if cfg.has(key):
        return cfg[key]
    return default_val

func get_section(cfg, section):
    if cfg.has(section):
        return cfg[section]
    return {}

func get_nested(cfg, section, key, default_val):
    if cfg.has(section):
        sec = cfg[section]
        if sec.has(key):
            return sec[key]
    return default_val

func merge(base, override, keys):
    result = {}
    for k in keys:
        if base.has(k):
            result.set(k, base[k])
    for k in keys:
        if override.has(k):
            result.set(k, override[k])
    return result

func from_env(key, default_val):
    val = os.getenv(key)
    if len(val) > 0:
        return val
    return default_val
