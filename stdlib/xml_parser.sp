# stdlib/xml_parser.sp -- XML parsing for SPECTRA (pure string, no xml module)

func _skip_ws(s, pos):
    n = len(s)
    while pos < n:
        c = s.sub(pos, pos+1)
        if c == " " or c == "\t" or c == "\n" or c == "\r":
            pos = pos + 1
        else:
            break
    return pos

func _read_name(s, pos):
    n = len(s)
    name = ""
    while pos < n:
        c = s.sub(pos, pos+1)
        lo = c.lower()
        ok = (lo >= "a" and lo <= "z") or (c >= "0" and c <= "9") or c == "_" or c == "-" or c == ":"
        if not ok:
            break
        name = name + c
        pos = pos + 1
    return [name, pos]

func _parse_attrs(s):
    attrs = {}
    pos = 0
    n = len(s)
    while pos < n:
        pos = _skip_ws(s, pos)
        if pos >= n:
            break
        res = _read_name(s, pos)
        name = res[0]
        pos = res[1]
        if len(name) == 0:
            pos = pos + 1
            continue
        pos = _skip_ws(s, pos)
        if pos < n and s.sub(pos, pos+1) == "=":
            pos = pos + 1
            pos = _skip_ws(s, pos)
            if pos < n and (s.sub(pos, pos+1) == "\"" or s.sub(pos, pos+1) == "'"):
                q = s.sub(pos, pos+1)
                pos = pos + 1
                val = ""
                while pos < n and s.sub(pos, pos+1) != q:
                    val = val + s.sub(pos, pos+1)
                    pos = pos + 1
                pos = pos + 1
                attrs.set(name, val)
        else:
            attrs.set(name, name)
    return attrs

func _make_node(tag, attrs, text_content, children):
    n = {}
    n.set("tag", tag)
    n.set("attrs", attrs)
    n.set("text", text_content)
    n.set("children", children)
    return n

# Returns [nodes_list, direct_text, new_pos]
func _parse(s, pos, stop_tag):
    n = len(s)
    nodes = []
    direct_text = ""
    while pos < n:
        c = s.sub(pos, pos+1)
        if c != "<":
            direct_text = direct_text + c
            pos = pos + 1
            continue
        pos = pos + 1
        if pos >= n:
            break
        nc = s.sub(pos, pos+1)
        # Comment
        if pos + 3 <= n and s.sub(pos, pos+3) == "!--":
            close = s.sub(pos + 3).find("-->")
            if close >= 0:
                pos = pos + 3 + close + 3
            else:
                pos = n
            continue
        # Closing tag
        if nc == "/":
            # Read the tag name to verify
            pos = pos + 1
            res = _read_name(s, pos)
            close_name = res[0]
            pos = res[1]
            # Skip to >
            while pos < n and s.sub(pos, pos+1) != ">":
                pos = pos + 1
            pos = pos + 1
            break
        # Processing instruction
        if nc == "?":
            while pos < n and s.sub(pos, pos+1) != ">":
                pos = pos + 1
            pos = pos + 1
            continue
        # Open tag
        res = _read_name(s, pos)
        tag = res[0]
        pos = res[1]
        if len(tag) == 0:
            while pos < n and s.sub(pos, pos+1) != ">":
                pos = pos + 1
            pos = pos + 1
            continue
        # Read tag attributes (everything until > or />)
        attr_raw = ""
        is_self = false
        while pos < n:
            c2 = s.sub(pos, pos+1)
            if c2 == ">":
                pos = pos + 1
                break
            if c2 == "/" and pos + 1 < n and s.sub(pos+1, pos+2) == ">":
                is_self = true
                pos = pos + 2
                break
            attr_raw = attr_raw + c2
            pos = pos + 1
        attrs = _parse_attrs(attr_raw)
        if is_self:
            nodes.append(_make_node(tag, attrs, "", []))
            continue
        # Recurse into children
        inner_res = _parse(s, pos, tag)
        inner_nodes = inner_res[0]
        inner_text = inner_res[1].strip()
        pos = inner_res[2]
        node = _make_node(tag, attrs, inner_text, inner_nodes)
        nodes.append(node)
    return [nodes, direct_text, pos]

func parse_xml(text):
    result = _parse(text, 0, "")
    root = _make_node("__root__", {}, "", result[0])
    return root

func find(node, tag):
    for child in node["children"]:
        if child["tag"] == tag:
            return child
    return null

func find_all(node, tag):
    result = []
    for child in node["children"]:
        if child["tag"] == tag:
            result.append(child)
    return result

func find_deep(node, tag):
    for child in node["children"]:
        if child["tag"] == tag:
            return child
        found = find_deep(child, tag)
        if found != null:
            return found
    return null

func find_all_deep(node, tag):
    result = []
    for child in node["children"]:
        if child["tag"] == tag:
            result.append(child)
        deep = find_all_deep(child, tag)
        for d in deep:
            result.append(d)
    return result

func attr(node, name):
    a = node["attrs"]
    if a.has(name):
        return a[name]
    return null

func inner_text(node):
    result = node["text"]
    for child in node["children"]:
        result = result + inner_text(child)
    return result

func children_of(node):
    return node["children"]

func tag_of(node):
    return node["tag"]
