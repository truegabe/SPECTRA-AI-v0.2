# stdlib/jsonlines.sp -- JSON Lines format for SPECTRA
# Each line in the file is a separate JSON object.
# Used for streaming datasets, logs, and large record collections.
#
# read_jsonl(path)          -> list of parsed objects
# write_jsonl(path, records)-> write list of dicts as JSONL
# append_jsonl(path, record)-> append one record to JSONL file
# stream_jsonl(path, fn)    -> call fn(record) for each line

import bytes
import json

func read_jsonl(path):
    raw = bytes.read_file(path)
    if raw == null:
        return []
    text = bytes.to_str(raw)
    result = []
    for line in text.split("\n"):
        line = line.strip()
        if len(line) > 0:
            obj = json.parse(line)
            if obj != null:
                result.append(obj)
    return result

func write_jsonl(path, records):
    content = ""
    for rec in records:
        content = content + json.stringify(rec) + "\n"
    bytes.write_file(path, bytes.from_str(content))
    return len(records)

func append_jsonl(path, record):
    line = json.stringify(record) + "\n"
    existing = bytes.read_file(path)
    content = ""
    if existing != null:
        content = bytes.to_str(existing)
    bytes.write_file(path, bytes.from_str(content + line))

func stream_jsonl(path, fn):
    raw = bytes.read_file(path)
    if raw == null:
        return 0
    text = bytes.to_str(raw)
    count = 0
    for line in text.split("\n"):
        line = line.strip()
        if len(line) > 0:
            obj = json.parse(line)
            if obj != null:
                fn(obj)
                count = count + 1
    return count

func filter_jsonl(path, pred_fn):
    records = read_jsonl(path)
    result = []
    for rec in records:
        if pred_fn(rec):
            result.append(rec)
    return result

func count_jsonl(path):
    raw = bytes.read_file(path)
    if raw == null:
        return 0
    text = bytes.to_str(raw)
    count = 0
    for line in text.split("\n"):
        if len(line.strip()) > 0:
            count = count + 1
    return count
