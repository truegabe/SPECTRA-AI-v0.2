# stdlib/html_parser.sp -- HTML parsing utilities for SPECTRA
# Uses html.text() (built-in) for stripping tags, plus string ops for extraction.
#
# strip_tags(html)         -> plain text (uses built-in html.text)
# find_tag(html, tag)      -> first occurrence content between <tag>...</tag>
# find_all_tags(html, tag) -> list of content strings between <tag>...</tag>
# find_attr(html, tag, attr) -> attribute value from first matching tag
# extract_links(html)      -> list of href values from <a> tags
# extract_images(html)     -> list of src values from <img> tags
# extract_tables(html)     -> list of rows (each row is list of cell strings)
# extract_meta(html, name) -> meta tag content value by name
# parse_links(html)        -> list of {href, text} dicts

import html

func strip_tags(h):
    return html.text(h)

func _find_between(s, open_tag, close_tag, from_pos):
    n = len(s)
    p = from_pos
    while p < n:
        lo = s.lower()
        ot = open_tag.lower()
        found = lo.sub(p).find(ot)
        if found < 0:
            return null
        tag_start = p + found
        # Find end of opening tag >
        gt = s.sub(tag_start).find(">")
        if gt < 0:
            return null
        content_start = tag_start + gt + 1
        # Find closing tag
        ct = close_tag.lower()
        rest = lo.sub(content_start)
        close_found = rest.find(ct)
        if close_found < 0:
            return null
        content = s.sub(content_start, content_start + close_found)
        return [content, content_start + close_found + len(ct)]
    return null

func find_tag(h, tag):
    open_tag = "<" + tag
    close_tag = "</" + tag + ">"
    result = _find_between(h, open_tag, close_tag, 0)
    if result == null:
        return null
    return result[0]

func find_all_tags(h, tag):
    open_tag = "<" + tag
    close_tag = "</" + tag + ">"
    results = []
    pos = 0
    while pos < len(h):
        result = _find_between(h, open_tag, close_tag, pos)
        if result == null:
            pos = len(h)
        else:
            results.append(result[0])
            pos = result[1]
    return results

func _get_attr_val(tag_str, attr_name):
    s = tag_str.lower()
    a = attr_name.lower() + "="
    pos = s.find(a)
    if pos < 0:
        return null
    pos = pos + len(a)
    if pos >= len(tag_str):
        return null
    q = tag_str.sub(pos, pos+1)
    if q == "\"" or q == "'":
        pos = pos + 1
        val = ""
        while pos < len(tag_str) and tag_str.sub(pos, pos+1) != q:
            val = val + tag_str.sub(pos, pos+1)
            pos = pos + 1
        return val
    val = ""
    while pos < len(tag_str):
        c = tag_str.sub(pos, pos+1)
        if c == " " or c == ">" or c == "/":
            break
        val = val + c
        pos = pos + 1
    return val

func find_attr(h, tag, attr_name):
    lo = h.lower()
    search = "<" + tag.lower()
    pos = lo.find(search)
    if pos < 0:
        return null
    gt = h.sub(pos).find(">")
    if gt < 0:
        return null
    tag_str = h.sub(pos, pos + gt)
    return _get_attr_val(tag_str, attr_name)

func extract_links(h):
    hrefs = []
    pos = 0
    lo = h.lower()
    while pos < len(h):
        found = lo.sub(pos).find("<a ")
        if found < 0:
            pos = len(h)
        else:
            tag_start = pos + found
            gt = h.sub(tag_start).find(">")
            if gt < 0:
                pos = len(h)
            else:
                tag_str = h.sub(tag_start, tag_start + gt)
                href = _get_attr_val(tag_str, "href")
                if href != null:
                    hrefs.append(href)
                pos = tag_start + gt + 1
    return hrefs

func extract_images(h):
    srcs = []
    pos = 0
    lo = h.lower()
    while pos < len(h):
        found = lo.sub(pos).find("<img")
        if found < 0:
            pos = len(h)
        else:
            tag_start = pos + found
            gt = h.sub(tag_start).find(">")
            if gt < 0:
                pos = len(h)
            else:
                tag_str = h.sub(tag_start, tag_start + gt)
                src = _get_attr_val(tag_str, "src")
                if src != null:
                    srcs.append(src)
                pos = tag_start + gt + 1
    return srcs

func parse_links(h):
    links = []
    pos = 0
    lo = h.lower()
    while pos < len(h):
        found = lo.sub(pos).find("<a ")
        if found < 0:
            pos = len(h)
        else:
            tag_start = pos + found
            gt = h.sub(tag_start).find(">")
            if gt < 0:
                pos = len(h)
            else:
                tag_str = h.sub(tag_start, tag_start + gt)
                href = _get_attr_val(tag_str, "href")
                content_start = tag_start + gt + 1
                close_pos = lo.sub(content_start).find("</a>")
                link_text = ""
                if close_pos >= 0:
                    raw = h.sub(content_start, content_start + close_pos)
                    link_text = html.text(raw)
                    pos = content_start + close_pos + 4
                else:
                    pos = content_start
                if href != null:
                    entry = {}
                    entry.set("href", href)
                    entry.set("text", link_text.strip())
                    links.append(entry)
    return links

func extract_meta(h, name):
    pos = 0
    lo = h.lower()
    while pos < len(h):
        found = lo.sub(pos).find("<meta")
        if found < 0:
            return null
        tag_start = pos + found
        gt = h.sub(tag_start).find(">")
        if gt < 0:
            return null
        tag_str = h.sub(tag_start, tag_start + gt)
        n_val = _get_attr_val(tag_str, "name")
        if n_val != null and n_val.lower() == name.lower():
            return _get_attr_val(tag_str, "content")
        pos = tag_start + gt + 1
    return null
