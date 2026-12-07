/* t36: an ELF image whose table offsets are not aligned for their entries
 * is refused, not read through misaligned pointers (no server).  The
 * test's own binary is copied with its section header offset, then a
 * symbol table's offset, moved by one byte. */
#include "ctv.h"
#include <elf.h>

#define CHECK(c, ...) do { if (!(c)) { printf ("t36 FAIL: " __VA_ARGS__); printf ("\n"); return 1; } } while (0)

static unsigned char *img;
static long len;

static int
write_copy (const char *path)
{
  FILE *f = fopen (path, "wb");

  if (f == NULL)
    {
      return -1;
    }
  fwrite (img, 1, (size_t) len, f);
  return fclose (f);
}

int
main (int argc, char **argv)
{
  FILE *f;
  Elf64_Ehdr *eh;
  Elf64_Shdr *sh;
  uint64_t v, l0, shoff;
  int i, rc;

  if (argc != 2)
    {
      return 2;
    }
  f = fopen ("/proc/self/exe", "rb");
  CHECK (f != NULL, "cannot read the test binary");
  fseek (f, 0, SEEK_END);
  len = ftell (f);
  rewind (f);
  img = malloc ((size_t) len);
  CHECK (img != NULL && fread (img, 1, (size_t) len, f) == (size_t) len, "cannot read the test binary");
  fclose (f);
  eh = (Elf64_Ehdr *) img;
  CHECK (write_copy (argv[1]) == 0 && elf_lookup (argv[1], "main", &v, &l0) == ELF_OK, "the copy as is: main not found");
  shoff = eh->e_shoff;
  eh->e_shoff = shoff - 1;	/* still inside the file: only the alignment is wrong */
  CHECK (write_copy (argv[1]) == 0, "write");
  rc = elf_lookup (argv[1], "main", &v, &l0);
  CHECK (rc == ELF_BAD, "section headers at an odd offset: %d (want ELF_BAD)", rc);
  eh->e_shoff = shoff;
  sh = (Elf64_Shdr *) (img + shoff);
  for (i = 0; i < eh->e_shnum; i++)
    {
      if (sh[i].sh_type == SHT_SYMTAB || sh[i].sh_type == SHT_DYNSYM)
	{
	  sh[i].sh_offset += 1;
	}
    }
  CHECK (write_copy (argv[1]) == 0, "write");
  rc = elf_lookup (argv[1], "main", &v, &l0);
  CHECK (rc == ELF_NOSYM, "symbol tables at odd offsets: %d (want ELF_NOSYM: skipped)", rc);
  printf ("t36 PASS: misaligned section headers refused, misaligned symbol tables skipped\n");
  return 0;
}
