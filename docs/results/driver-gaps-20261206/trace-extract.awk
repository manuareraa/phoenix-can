# traceprinter sometimes prints a user string event without its STR:"..." text, but always with the
# payload words d0..dN (little-endian bytes of the string), so we decode those ourselves.
function ts(s,   a) { split(s, a, "."); return a[1] * 1000 + a[2] + substr(a[3], 1, 3) / 1000 }   # "S.mmm.uuuus" -> ms
function hex(h,   i, v, c) { v = 0; h = tolower(h); for (i = 1; i <= length(h); i++) { c = index("0123456789abcdef", substr(h, i, 1)) - 1; v = v * 16 + c }; return v }
function str(line,   out, w, k, b, rest, tok) { out = ""; rest = line
    while (match(rest, /d[0-9]+:0x[0-9a-fA-F]+/)) { tok = substr(rest, RSTART, RLENGTH); w = hex(substr(tok, index(tok, "x") + 1)); rest = substr(rest, RSTART + RLENGTH)
        for (k = 0; k < 4; k++) { b = int(w / (256 ^ k)) % 256; if (b == 0) return out; out = out sprintf("%c", b) } }
    return out }
function ev(line,   m) { if (match(line, /:EVENT:[0-9]+/)) return substr(line, RSTART + 7, RLENGTH - 7) + 0; return -1 }
/USREVENT/ { e = ev($0); t = str($0)
    if (e == 4) { if (pend) fin(); match(t, /pid [0-9]+/); victim = substr(t, RSTART + 4, RLENGTH - 4); tk = ts($1); td = tc = tst = tsv = ""; pend = 1; nk++; next }
    if (pend && e == 1 && tst == "") { tst = ts($1); next }
    if (pend && e == 2 && tsv == "") { tsv = ts($1); fin(); next }
    next }
/CONTROL +:DROPPED/ { if (pend) dropped_in_window = 1; next }
pend && /PROCESS +:PROCDESTROY/ && $0 ~ (" pid:" victim "( |$)") && td == "" { td = ts($1); next }
pend && /PROCESS +:PROCCREATE_NAME/ { ctime = ts($1); wantname = 1; next }
wantname && /name:/ { wantname = 0; if ($0 ~ /phoenix-be/ && tc == "") tc = ctime; next }
function d(x) { return x == "" ? "-" : sprintf("%.3f", x - tk) }
function fin() { printf "KILL victim=%s destroyed_ms=%s created_ms=%s start_ms=%s serving_ms=%s%s\n", victim, d(td), d(tc), d(tst), d(tsv), dropped_in_window ? " TRACE_DROPPED" : ""; pend = 0; dropped_in_window = 0 }
END { if (pend) fin() }
