/* t31: the transaction table is read again every window (no server).
 * The tool reads this process as its target: a log_Gl image whose pointer
 * names an array of descriptor pointers, as the engine keeps all_tdes.
 *   1 the probe finds the array and counts its descriptors
 *   2 nothing changed: the recheck changes nothing
 *   3 the engine reallocated the array elsewhere, larger (restart recovery
 *     with more transactions than slots; the old block is freed): the new
 *     array and its count are used, the pointer image is of the new array
 *   4 the array grew in place (same address): the new count
 *   5 the array is gone (shutdown: pointer cleared): no table
 *   6 it is back: the table again
 *   0 (first) attached before the table was built: found on a later window
 *   0b the probe found the table (I-6) but its next step (I-7) failed: the
 *      whole probe is tried again and the degradation lifted
 * After each change the CLIENTIDS lock scan runs over the new count (its
 * arrays follow it: the sanitizer run of this test checks their bounds). */
#include "../src/ctv.h"
#include <sys/mman.h>

int tran_table_recheck (void) __attribute__((weak));

/* one pointer read made to fail (the engine's table read half-built by
 * the probe): the probe's second step (I-7) refuses after its first (I-6)
 * found the table */
static uint64_t g_fail_at;
int __real_mem_read_ptr (uint64_t addr, uint64_t * p);
int
__wrap_mem_read_ptr (uint64_t addr, uint64_t * p)
{
  if (g_fail_at != 0 && addr == g_fail_at)
    {
      g_fail_at = 0;
      return -1;
    }
  return __real_mem_read_ptr (addr, p);
}

#include "../src/ctv_tran.c"

#define TDES_BYTES 1024
#define OFF_TI 16
#define SLOTS 4096

static unsigned char *tdes_pool;

static uint64_t *
array_of (int n)
{
  uint64_t *a = mmap (NULL, SLOTS * 8, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  int k;

  for (k = 0; k < n; k++)
    {
      a[k] = (uint64_t) (uintptr_t) (tdes_pool + (size_t) k * TDES_BYTES);
    }
  return a;
}

#define CHECK(c, ...) do { if (!(c)) { printf ("t31 FAIL: " __VA_ARGS__); printf ("\n"); return 1; } } while (0)

int
main (void)
{
  unsigned char *log_gl = mmap (NULL, 65536, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  uint64_t *a1, *a2, **slot = (uint64_t **) (log_gl + 0x80);
  uint64_t tdes;
  int k;

  tdes_pool = mmap (NULL, (size_t) SLOTS * TDES_BYTES, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  for (k = 0; k < SLOTS; k++)
    {
      int32_t ti = k, trid = k == 0 ? 0 : -1;

      memcpy (tdes_pool + (size_t) k * TDES_BYTES + OFF_TI, &ti, 4);
      memcpy (tdes_pool + (size_t) k * TDES_BYTES + OFF_TI + 4, &trid, 4);
    }
  CHECK (mem_open (getpid ()) == 0, "cannot read this process");
  a1 = array_of (100);

  /* 0: attached before the engine built the table (pointer not set): the
   * probe refuses; the next window tries it again and finds it */
  *slot = NULL;
  CHECK (tran_probe ((uint64_t) (uintptr_t) log_gl) != NULL && tran_geom.all_tdes == 0, "a table found where there is none");
  deg_set (DEG_TRAN, 1);
  CHECK (tran_table_recheck () == 0 && tran_geom.all_tdes == 0, "still none: reported as found");
  *slot = a1;
  CHECK (tran_table_recheck () == 0, "tried again sooner than TRAN_RETRY_S");
  tran_retry_at -= TRAN_RETRY_S;	/* the next window, TRAN_RETRY_S later */
  CHECK (tran_table_recheck () == 1 && tran_geom.all_tdes == (uint64_t) (uintptr_t) a1 && tran_geom.ntran == 100,
	 "the table built after the attach is not found (array %llx, count %d)",
	 (unsigned long long) tran_geom.all_tdes, tran_geom.ntran);
  CHECK (!(degraded & DEG_TRAN) && tran_refused == NULL, "found, yet still degraded");
  /* 0b: the first step of the probe finds the table, the second (I-7, the
   * descriptor spacing) fails: the run must try the whole probe again and
   * lift the degradation once it holds, not keep the address of a probe
   * that did not finish */
  tran_geom.all_tdes = 0;
  tran_geom.at = 0;
  tran_geom.max_scan = 0;
  ptrs_n = 0;			/* as at the start: no pointer image yet */
  g_fail_at = (uint64_t) (uintptr_t) a1 + 8;	/* all_tdes[1] */
  CHECK (tran_probe ((uint64_t) (uintptr_t) log_gl) != NULL, "I-7 made to fail, yet the probe held");
  CHECK (tran_geom.all_tdes == 0 && tran_geom.at == 0, "a probe that did not finish keeps its address (at %llx)",
	 (unsigned long long) tran_geom.at);
  deg_set (DEG_TRAN, 1);
  tran_retry_at -= TRAN_RETRY_S;
  CHECK (tran_table_recheck () == 1 && tran_geom.all_tdes == (uint64_t) (uintptr_t) a1 && tran_geom.ntran == 100
	 && tran_geom.max_scan > 0 && !(degraded & DEG_TRAN),
	 "after an unfinished probe: array %llx count %d max_scan %d degraded %s",
	 (unsigned long long) tran_geom.all_tdes, tran_geom.ntran, tran_geom.max_scan,
	 degraded & DEG_TRAN ? "yes" : "no");
  tran_geom.all_tdes = 0;	/* the probe of step 1 starts from scratch */
  tran_geom.at = 0;

  /* 1 */
  CHECK (tran_probe ((uint64_t) (uintptr_t) log_gl) == NULL, "the probe refused the table");
  CHECK (tran_geom.all_tdes == (uint64_t) (uintptr_t) a1 && tran_geom.ntran == 100 && tran_geom.off_ti == OFF_TI,
	 "probe: array %llx count %d off %d", (unsigned long long) tran_geom.all_tdes, tran_geom.ntran, tran_geom.off_ti);
  CHECK (tran_table_recheck != NULL, "the table is never read again after the probe");
  (void) tran_lock_clientids (tran_geom.ntran, 0);	/* its arrays are sized by the count of now */

  /* 2 */
  CHECK (tran_table_recheck () == 0 && tran_geom.ntran == 100, "an unchanged table reported as changed");

  /* 3 */
  a2 = array_of (300);
  *slot = a2;
  memset (a1, 0x5a, SLOTS * 8);	/* the freed block holds anything */
  CHECK (tran_table_recheck () == 1, "a moved table not seen");
  CHECK (tran_geom.all_tdes == (uint64_t) (uintptr_t) a2 && tran_geom.ntran == 300,
	 "moved: array %llx (want %llx) count %d (want 300)", (unsigned long long) tran_geom.all_tdes,
	 (unsigned long long) (uintptr_t) a2, tran_geom.ntran);
  (void) tdes_ptrs_load ();
  (void) tran_lock_clientids (tran_geom.ntran, 16);	/* no client yet: the lazy scan over 300 slots */
  CHECK (ptrs_n == 300 && tdes_at (250, &tdes) == 0 && tdes == a2[250], "slot 250 of the new array is not read (image of %d)", ptrs_n);

  /* 4 */
  for (k = 300; k < 450; k++)
    {
      a2[k] = (uint64_t) (uintptr_t) (tdes_pool + (size_t) k * TDES_BYTES);
    }
  CHECK (tran_table_recheck () == 1 && tran_geom.ntran == 450, "grown in place: count %d (want 450)", tran_geom.ntran);
  (void) tdes_ptrs_load ();	/* the pointer image must have room for 450 */
  (void) tran_lock_clientids (tran_geom.ntran, 0);
  CHECK (ptrs_n == 450 && tdes_at (449, &tdes) == 0 && tdes == a2[449], "slot 449 after the growth is not read (image of %d)", ptrs_n);

  /* 5 */
  *slot = NULL;
  CHECK (tran_table_recheck () == 1 && tran_geom.all_tdes == 0 && tran_geom.ntran == 0, "a cleared pointer still gives a table");
  (void) tdes_ptrs_load ();
  CHECK (tran_table_recheck () == 0, "no table, nothing changed: reported as changed");

  /* 6 */
  *slot = a2;
  CHECK (tran_table_recheck () == 1 && tran_geom.all_tdes == (uint64_t) (uintptr_t) a2 && tran_geom.ntran == 450,
	 "the table back: count %d", tran_geom.ntran);
  printf ("t31 PASS: the transaction table built after the attach (also after a probe that did not finish), moved, grown in place, gone and back is followed every window\n");
  return 0;
}
