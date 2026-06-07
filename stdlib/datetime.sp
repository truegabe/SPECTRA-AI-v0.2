# stdlib/datetime.sp -- Date and time for SPECTRA
# Built on os.time() (Unix timestamp). All UTC.
import os
func now():
    return os.time()
func pad2(n):
    v = toint(n)
    if v < 0:
        v = -v
    s = tostr(v)
    if len(s) < 2:
        return "0" + s
    return s
func pad4(n):
    s = tostr(toint(n))
    while len(s) < 4:
        s = "0" + s
    return s
func to_parts(ts):
    secs = toint(ts)
    day_secs = secs % 86400
    if day_secs < 0:
        day_secs = day_secs + 86400
    hour = toint(day_secs / 3600)
    minute = toint((day_secs % 3600) / 60)
    sec  = day_secs % 60
    days = toint(secs / 86400)
    weekday = (days + 3) % 7
    if weekday < 0:
        weekday = weekday + 7
    z = days + 719468
    era = toint(z / 146097)
    if z < 0 and z % 146097 != 0:
        era = era - 1
    doe = z - era * 146097
    yoe = toint((doe - toint(doe/1460) + toint(doe/36524) - toint(doe/146096)) / 365)
    y   = yoe + era * 400
    doy = doe - (365*yoe + toint(yoe/4) - toint(yoe/100))
    mp  = toint((5*doy + 2) / 153)
    d   = doy - toint((153*mp + 2)/5) + 1
    m   = mp + 3
    if mp >= 10:
        m = m - 12
        y = y + 1
    p = {}
    p.set("year", y); p.set("month", m); p.set("day", d)
    p.set("hour", hour); p.set("min", minute); p.set("sec", sec)
    p.set("weekday", weekday)
    return p
func format_date(ts):
    p = to_parts(ts)
    return pad4(p["year"]) + "-" + pad2(p["month"]) + "-" + pad2(p["day"])
func format_time(ts):
    p = to_parts(ts)
    return pad2(p["hour"]) + ":" + pad2(p["min"]) + ":" + pad2(p["sec"])
func format_datetime(ts):
    return format_date(ts) + " " + format_time(ts)
func add_seconds(ts, n):
    return ts + n * 1.0
func add_minutes(ts, n):
    return ts + n * 60.0
func add_hours(ts, n):
    return ts + n * 3600.0
func add_days(ts, n):
    return ts + n * 86400.0
func diff_seconds(a, b):
    return b - a
func is_before(a, b):
    return a < b
func is_after(a, b):
    return a > b
func elapsed(ts):
    return os.time() - ts
