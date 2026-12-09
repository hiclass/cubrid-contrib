/* t35: text from outside and its columns (no server).
 *   1 bidirectional controls (U+061C, U+200E-200F, U+202A-202E,
 *     U+2066-2069) are not printable: a client-chosen program or host name
 *     cannot reorder what is shown around it
 *   2 utf8_cols of every code point from U+0000, written for the script to compare
 *     with Python's unicodedata (wide = 2, combining / zero width = 0)
 *   3 buf_cat: once a piece is cut, nothing more is appended after it */
#include "ctv.h"
#include "ctv_width.h"

#define CHECK(c, ...) do { if (!(c)) { printf ("t35 FAIL: " __VA_ARGS__); printf ("\n"); return 1; } } while (0)

static int
enc (unsigned cp, char *o)
{
  if (cp < 0x80)
    {
      o[0] = (char) cp;
      return 1;
    }
  if (cp < 0x800)
    {
      o[0] = (char) (0xC0 | (cp >> 6));
      o[1] = (char) (0x80 | (cp & 0x3F));
      return 2;
    }
  if (cp < 0x10000)
    {
      o[0] = (char) (0xE0 | (cp >> 12));
      o[1] = (char) (0x80 | ((cp >> 6) & 0x3F));
      o[2] = (char) (0x80 | (cp & 0x3F));
      return 3;
    }
  o[0] = (char) (0xF0 | (cp >> 18));
  o[1] = (char) (0x80 | ((cp >> 12) & 0x3F));
  o[2] = (char) (0x80 | ((cp >> 6) & 0x3F));
  o[3] = (char) (0x80 | (cp & 0x3F));
  return 4;
}

int
main (int argc, char **argv)
{
  static const unsigned bidi[] = { 0x61C, 0x200E, 0x200F, 0x202A, 0x202B, 0x202C, 0x202D, 0x202E,
    0x2066, 0x2067, 0x2068, 0x2069
  };
  char s[32], b[10];
  size_t i, pos = 0;
  unsigned cp;
  FILE *f;

  if (argc != 2)
    {
      return 2;
    }
  for (i = 0; i < sizeof (bidi) / sizeof (bidi[0]); i++)
    {
      int n = enc (bidi[i], s + 2);

      memcpy (s, "ab", 2);
      memcpy (s + 2 + n, "cd", 3);
      CHECK (!is_printable_text (s), "U+%04X taken as printable", bidi[i]);
      text_sanitize (s);
      CHECK (strncmp (s, "ab", 2) == 0 && strcmp (s + 2 + n, "cd") == 0 && memchr (s + 2, '?', (size_t) n) != NULL
	     && is_printable_text (s), "U+%04X not sanitized: '%s'", bidi[i], s);
    }
  /* neighbours that are text stay */
  enc (0x2029, s);		/* paragraph separator: not a bidi control */
  s[3] = '\0';
  CHECK (is_printable_text (s), "U+2029 refused");
  f = fopen (argv[1], "w");
  CHECK (f != NULL, "cannot write %s", argv[1]);
  fprintf (f, "%s\n", CTV_WIDTH_UNICODE);
  for (cp = 0; cp < 0x110000; cp++)
    {
      int n;

      if (cp >= 0xD800 && cp <= 0xDFFF)
	{
	  fputc ('-', f);
	  continue;
	}
      n = enc (cp, s);
      fputc ('0' + utf8_cols (s, n), f);
    }
  fputc ('\n', f);
  fclose (f);
  buf_cat (b, sizeof (b), &pos, "%s", "abcdefghijkl");
  CHECK (strcmp (b, "abcdefghi") == 0, "cut: '%s'", b);
  buf_cat (b, sizeof (b), &pos, "%s", "XY");
  CHECK (strcmp (b, "abcdefghi") == 0, "appended after a cut: '%s'", b);
  pos = 0;
  buf_cat (b, sizeof (b), &pos, "%s", "abcdefg\xea\xb0\x80");	/* a 3-byte character over the end */
  CHECK (strcmp (b, "abcdefg") == 0, "cut inside a character: '%s'", b);
  buf_cat (b, sizeof (b), &pos, "%s", "X");
  CHECK (strcmp (b, "abcdefg") == 0, "appended after a cut at a character: '%s'", b);
  printf ("t35 PASS (C): bidi controls sanitized; nothing appended after a cut\n");
  return 0;
}
