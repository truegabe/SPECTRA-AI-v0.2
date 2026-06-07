# stdlib/csv.sp -- CSV for SPECTRA. No else: blocks anywhere.

func _needs_quoting(s):
    i = 0
    while i < len(s):
        c = s.sub(i, i+1)
        if c == "," or c == "\n" or c == "\r" or c == "\"":
            return true
        i = i + 1
    return false

func _escape_field(s):
    if not _needs_quoting(s):
        return s
    escaped = "\""
    i = 0
    while i < len(s):
        c = s.sub(i, i+1)
        if c == "\"":
            escaped = escaped + "\"\""
        if c != "\"":
            escaped = escaped + c
        i = i + 1
    return escaped + "\""

func to_csv(rows):
    result = ""
    ri = 0
    while ri < len(rows):
        if ri > 0:
            result = result + "\n"
        row = rows[ri]
        fi = 0
        while fi < len(row):
            if fi > 0:
                result = result + ","
            result = result + _escape_field(tostr(row[fi]))
            fi = fi + 1
        ri = ri + 1
    return result

func _read_quoted(s, start):
    n = len(s)
    pos = start
    field = ""
    done = false
    while pos < n and not done:
        c = s.sub(pos, pos+1)
        if c == "\"":
            pos = pos + 1
            nq = pos < n and s.sub(pos, pos+1) == "\""
            if nq:
                field = field + "\""
                pos = pos + 1
            if not nq:
                done = true
        if not done and c != "\"":
            field = field + c
            pos = pos + 1
    return [field, pos]

func _read_plain(s, start):
    n = len(s)
    pos = start
    field = ""
    done = false
    while pos < n and not done:
        c = s.sub(pos, pos+1)
        if c == "," or c == "\n" or c == "\r":
            done = true
        if not done:
            field = field + c
            pos = pos + 1
    return [field, pos]

func _next_field(text, pos):
    n = len(text)
    field = ""
    new_pos = pos
    is_quoted = pos < n and text.sub(pos, pos+1) == "\""
    if is_quoted:
        new_pos = pos + 1
        res = _read_quoted(text, new_pos)
        field = res[0]
        new_pos = res[1]
    if not is_quoted:
        res = _read_plain(text, pos)
        field = res[0]
        new_pos = res[1]
    end_of_row = true
    if new_pos < n:
        c = text.sub(new_pos, new_pos+1)
        if c == ",":
            new_pos = new_pos + 1
            end_of_row = false
        if c == "\r":
            new_pos = new_pos + 1
            if new_pos < n and text.sub(new_pos, new_pos+1) == "\n":
                new_pos = new_pos + 1
        if c == "\n":
            new_pos = new_pos + 1
    return [field, new_pos, end_of_row]

func parse(text):
    rows = []
    n = len(text)
    pos = 0
    while pos < n:
        row = []
        row_done = false
        while not row_done:
            res = _next_field(text, pos)
            row.append(res[0])
            pos = res[1]
            row_done = res[2]
        rows.append(row)
    return rows

func parse_header(text):
    rows = parse(text)
    out = {}
    if len(rows) == 0:
        out.set("headers", [])
        out.set("rows", [])
        return out
    headers = rows[0]
    data_rows = []
    ri = 1
    while ri < len(rows):
        row = rows[ri]
        record = {}
        hi = 0
        while hi < len(headers) and hi < len(row):
            record.set(headers[hi], row[hi])
            hi = hi + 1
        data_rows.append(record)
        ri = ri + 1
    out.set("headers", headers)
    out.set("rows", data_rows)
    return out
