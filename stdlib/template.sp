# stdlib/template.sp -- String templating for SPECTRA
# render(template, vars)    -> replace {{var}} with values
# render_list(tpl, items)   -> render template for each item, join results
# render_file(path, vars)   -> load template from file and render
# render_cond(tpl, vars)    -> supports {{#if var}}...{{/if}}
# render_each(tpl, vars)    -> supports {{#each list}}...{{/each}}
# escape_template(s)        -> escape {{ and }} in user input

import bytes

func _find_tag(s, pos):
    n = len(s)
    start = s.sub(pos).find("{{")
    if start < 0:
        return null
    abs_start = pos + start
    end = s.sub(abs_start + 2).find("}}")
    if end < 0:
        return null
    abs_end = abs_start + 2 + end
    content = s.sub(abs_start + 2, abs_end).strip()
    return [abs_start, abs_end + 2, content]

func render(template, vars):
    result = template
    done = false
    while not done:
        tag = _find_tag(result, 0)
        if tag == null:
            done = true
        else:
            before = result.sub(0, tag[0])
            after = result.sub(tag[1])
            key = tag[2]
            val = ""
            if vars.has(key):
                val = tostr(vars[key])
            result = before + val + after
    return result

func render_with_default(template, vars, default_val):
    result = template
    done = false
    while not done:
        tag = _find_tag(result, 0)
        if tag == null:
            done = true
        else:
            before = result.sub(0, tag[0])
            after = result.sub(tag[1])
            key = tag[2]
            val = default_val
            if vars.has(key):
                val = tostr(vars[key])
            result = before + val + after
    return result

func render_list(template, items, sep):
    parts = []
    for item in items:
        if type(item) == "map":
            parts.append(render(template, item))
        else:
            v = {}
            v.set("item", item)
            v.set("value", item)
            parts.append(render(template, v))
    result = parts[0]
    i = 1
    while i < len(parts):
        result = result + sep + parts[i]
        i = i + 1
    return result

func render_file(path, vars):
    raw = bytes.read_file(path)
    if raw == null:
        return null
    return render(bytes.to_str(raw), vars)

func _find_block(s, open_prefix, close_tag, from_pos):
    # open_prefix: e.g. "#if " or "#each "
    # Finds {{#if KEY}} ... {{/if}} pattern
    lo = s.lower()
    search_open = "{{" + open_prefix.lower()
    ct = ("{{" + close_tag + "}}").lower()
    start = lo.sub(from_pos).find(search_open)
    if start < 0:
        return null
    abs_start = from_pos + start
    # Find the closing }} of the open tag
    open_end = s.sub(abs_start + 2).find("}}")
    if open_end < 0:
        return null
    abs_open_end = abs_start + 2 + open_end + 2
    # Extract the key from inside the open tag
    key_part = s.sub(abs_start + 2 + len(open_prefix), abs_open_end - 2).strip()
    # Find the close tag
    end = lo.sub(abs_open_end).find(ct)
    if end < 0:
        return null
    abs_end = abs_open_end + end
    content = s.sub(abs_open_end, abs_end)
    return [abs_start, abs_end + len(ct), content, key_part]

func render_cond(template, vars):
    result = template
    done = false
    while not done:
        block = _find_block(result, "#if ", "/if", 0)
        if block == null:
            done = true
        else:
            cond_key = block[3]
            cond_val = false
            if vars.has(cond_key):
                v = vars[cond_key]
                if type(v) == "bool":
                    cond_val = v
                else:
                    if type(v) == "int" or type(v) == "float":
                        cond_val = v != 0
                    else:
                        cond_val = len(tostr(v)) > 0
            before = result.sub(0, block[0])
            after = result.sub(block[1])
            if cond_val:
                result = before + render(block[2], vars) + after
            else:
                result = before + after
    return render(result, vars)

func render_each(template, vars):
    result = template
    done = false
    while not done:
        block = _find_block(result, "#each ", "/each", 0)
        if block == null:
            done = true
        else:
            list_key = block[3]
            before = result.sub(0, block[0])
            after = result.sub(block[1])
            inner_tpl = block[2]
            inner_result = ""
            if vars.has(list_key):
                items = vars[list_key]
                if type(items) == "list":
                    idx = 0
                    for item in items:
                        item_vars = {}
                        if type(item) == "map":
                            keys = item.keys()
                            for k in keys:
                                item_vars.set(k, item[k])
                        else:
                            item_vars.set("item", item)
                            item_vars.set("value", item)
                        item_vars.set("index", idx)
                        inner_result = inner_result + render(inner_tpl, item_vars)
                        idx = idx + 1
            result = before + inner_result + after
    return render(result, vars)

func escape_template(s):
    s2 = s.replace("{{", "\\{\\{")
    s2 = s2.replace("}}", "\\}\\}")
    return s2
