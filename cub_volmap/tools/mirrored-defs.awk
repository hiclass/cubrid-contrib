# mirrored-defs.awk - print "NAME<TAB>normalised definition" for each name in NAMES, "-" when not found.
#   awk -v NAMES="spage_slot FILE_TYPE" -f mirrored-defs.awk slotted_page.h
# Comments and white space are dropped. A name may be a struct/union/enum tag, the name of an anonymous typedef,
# a macro, a constant, a scalar typedef, or an enumerator (the whole enum is printed). Plain POSIX awk.
function squeeze(t) {
  gsub(/[ \t\r]+/, " ", t)
  gsub(/ *[{] */, "{", t); gsub(/ *[}] */, "}", t); gsub(/ *; */, ";", t); gsub(/ *, */, ",", t)
  gsub(/ *= */, "=", t); gsub(/ *\( */, "(", t); gsub(/ *\) */, ")", t); gsub(/ *\* */, "*", t)
  gsub(/ *: */, ":", t); gsub(/,}/, "}", t); sub(/^ /, "", t); sub(/ $/, "", t)
  return t
}
# Braces are matched in hid(t): the text with the characters inside literals blanked, position for position.
function hid(t,   out, i, c, q, n) {
  if (t !~ /["']/) return t
  n = length(t); q = ""; out = ""
  for (i = 1; i <= n; i++) {
    c = substr(t, i, 1)
    if (q != "") {
      if (c == "\\") { out = out "__"; i++; continue }
      if (c == q) q = ""; else c = "_"
    } else if (c == "\"" || (c == "'" && substr(t, i - 1, 1) !~ /[0-9A-Za-z_]/)) q = c
    out = out c
  }
  return out
}
# One source line without comments. "inc" (inside a block comment) carries over to the next line.
function uncomment(line,   out, n, i, c, q) {
  if (!inc && line !~ /\/[*\/]/) return line
  out = ""; q = ""; n = length(line)
  for (i = 1; i <= n; i++) {
    c = substr(line, i, 1)
    if (inc) { if (c == "*" && substr(line, i + 1, 1) == "/") { inc = 0; i++; out = out " " } continue }
    if (q != "") {
      if (c == "\\") { out = out c substr(line, ++i, 1); continue }
      if (c == q) q = ""
    } else if (c == "\"" || (c == "'" && substr(line, i - 1, 1) !~ /[0-9A-Za-z_]/)) q = c
    else if (c == "/" && substr(line, i + 1, 1) == "/") break
    else if (c == "/" && substr(line, i + 1, 1) == "*") { inc = 1; i++; continue }
    out = out c
  }
  return out
}
function close_brace(t, p,   d, i, c) {
  t = hid(t)
  for (i = p; i <= length(t); i++) {
    c = substr(t, i, 1)
    if (c == "{") d++
    else if (c == "}" && --d == 0) return i
  }
  return 0
}
function open_brace(t, p,   d, i, c) {
  t = hid(t)
  for (i = p; i > 0; i--) {
    c = substr(t, i, 1)
    if (c == "}") d++
    else if (c == "{" && --d <= 0) return i
  }
  return 0
}
function enum_of(nm,   base, rest, re, p, o, e) {
  re = "[{,] ?" nm " ?(=[^,{}]*)?[,}]"
  base = 0; rest = txt
  while (match(rest, re)) {
    p = base + RSTART
    o = (substr(txt, p, 1) == "{") ? p : open_brace(txt, p)
    if (o && substr(txt, (o > 80) ? o - 80 : 1, (o > 80) ? 80 : o - 1) ~ /(^|[^A-Za-z0-9_])enum( [A-Za-z_][A-Za-z0-9_ ]*)?(:[^;{}]*)? ?$/) {
      e = close_brace(txt, o)
      return "enum" squeeze(substr(txt, o, e - o + 1))
    }
    base = p; rest = substr(txt, p + 1)
  }
  return ""
}
function flush_part() { txt = txt part; part = ""; np = 0 }
{
  line = $0; sub(/\r$/, "", line)
  more = (line ~ /\\$/)
  if (more) sub(/\\$/, "", line)
  out = uncomment(line)
  if (cont) {			# a continued #define
    def = def " " out
    if (!more) { cont = 0; D[++nd] = def }
    next
  }
  if (out ~ /^[ \t]*#[ \t]*define/) {
    def = out
    if (more) cont = 1; else D[++nd] = def
    next
  }
  part = part " " out
  if (++np >= 200) flush_part()
}
END {
  flush_part()
  gsub(/[ \t]+/, " ", txt)
  n = split(NAMES, N, " ")
  for (k = 1; k <= n; k++) {
    nm = N[k]; r = ""
    for (i = 1; i <= nd; i++) {
      d = D[i]
      if (d ~ ("^[ \t]*#[ \t]*define[ \t]+" nm "([ \t(]|$)")) { sub(/^[ \t]*#[ \t]*define[ \t]+/, "", d); r = r "|" squeeze(d) }
    }
    if (r == "" && match(txt, "(struct|union|enum|enum class) " nm " ?(:[^{;]*)?[{]")) {
      s = RSTART; e = close_brace(txt, RSTART + RLENGTH - 1)
      if (e) r = squeeze(substr(txt, s, e - s + 1))
    }
    if (r == "" && match(txt, "[}] ?" nm " ?;")) {
      e = RSTART; s = open_brace(txt, e)
      if (s) r = squeeze(substr(txt, s, e - s + 1))
    }
    if (r == "" && match(txt, "const(expr)? [^;{}()]*[ *]" nm " ?[={][^;]*;")) r = squeeze(substr(txt, RSTART, RLENGTH))
    if (r == "" && match(txt, "typedef [^;{}()]*[ *]" nm " ?;")) {
      r = squeeze(substr(txt, RSTART, RLENGTH))
      if (r ~ /^typedef (struct|union|enum) /) r = ""
    }
    if (r == "") r = enum_of(nm)
    print nm "\t" (r == "" ? "-" : r)
  }
}
