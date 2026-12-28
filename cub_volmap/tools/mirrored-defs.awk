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
function close_brace(t, p,   d, i, c) {
  for (i = p; i <= length(t); i++) {
    c = substr(t, i, 1)
    if (c == "{") d++
    else if (c == "}" && --d == 0) return i
  }
  return 0
}
function open_brace(t, p,   d, i, c) {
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
{ line = $0; sub(/\r$/, "", line) }
cont {
  # a continued #define; comments inside it are dropped with the rest below
  def = def " " line
  if (line ~ /\\$/) sub(/\\$/, "", def)
  else { cont = 0; gsub(/\/\*([^*]|\*+[^*\/])*\*+\//, " ", def); D[++nd] = def }
  next
}
{
  out = ""
  while (length(line)) {
    if (inc) {
      i = index(line, "*/")
      if (!i) break
      line = substr(line, i + 2); inc = 0
      continue
    }
    a = index(line, "/*"); b = index(line, "//")
    if (b && (!a || b < a)) { out = out substr(line, 1, b - 1); break }
    if (!a) { out = out line; break }
    out = out substr(line, 1, a - 1) " "; line = substr(line, a + 2); inc = 1
  }
  if (out ~ /^[ \t]*#[ \t]*define/) {
    def = out
    if (out ~ /\\$/) { sub(/\\$/, "", def); cont = 1 } else D[++nd] = def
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
