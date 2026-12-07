/* t42: the OS state table of a window full (no server).  A window keeps
 * OS_MAX (thread, CS) entries; here 8 threads each hold every one of 18 CSs
 * in turn (144 pairs, one a sample).  The pairs past the 128th get no entry:
 * their state is "not known" - never another pair's entry, and the entries
 * kept hold only their own pair's readings.  Target reads are replaced. */
#include "../src/ctv_sampler.c"

#define OWNER(s) (0x7f0000100000ULL + (uint64_t) (s) * 0x1000)

static double g_now = 100.0;

double
__wrap_mono_s (void)
{
  return g_now;
}

int
__wrap_thr_index_of_tid_mem (uint64_t tid)
{
  return tid >= OWNER (0) && tid < OWNER (8) ? (int) ((tid - OWNER (0)) / 0x1000) : -1;
}

int
__wrap_thr_slot_is (int slot, uint64_t owner)
{
  (void) slot;
  (void) owner;
  return 1;
}

int
__wrap_thr_tid_of (int slot)
{
  return 1000 + slot;
}

int
__wrap_os_task_comm (int pid, int tid, char *out, size_t n)
{
  (void) pid;
  snprintf (out, n, "thread-%d", tid);
  return 0;
}

int
__wrap_os_task_state (int pid, int tid, char *state, long *ticks)
{
  (void) pid;
  *state = 'R';
  *ticks = tid;
  return 0;
}

int
__wrap_cs_owner_now (uint64_t cs_base, const CS_LAYOUT * l, int i, uint64_t * owner)
{
  memcpy (owner, (const unsigned char *) (uintptr_t) cs_base + (size_t) i * l->stride + l->off_owner, 8);
  return 0;
}

#define CHECK(c, ...) do { if (!(c)) { printf ("t42 FAIL: " __VA_ARGS__); printf ("\n"); return 1; } } while (0)

int
main (void)
{
  CS_LAYOUT lo;
  CS_ROW rows[MAX_CS];
  LIVE_WIN *w;
  int k, j;

  memset (&lo, 0, sizeof (lo));
  lo.stride = 160;
  lo.count = 18;
  lo.off_stats = 152;
  lo.off_rwlock = lo.off_stats - CS_STATS_TO_RWLOCK;
  lo.off_owner = lo.off_stats - CS_STATS_TO_OWNER;
  lo.off_tran = lo.off_stats - 8;
  w = live_win_new (lo.count, lo.stride, 1, 1);	/* 1 Hz: every sample read */
  w->no_disk = 1;
  w->cs_base = (uint64_t) (uintptr_t) w->blob;
  live_win_reset (w, lo.count);
  for (k = 0; k < 144; k++)
    {
      int cs = k % 18, slot = k / 18;
      int32_t rwlock = -1, tran = 0;
      uint64_t owner = OWNER (slot);
      unsigned char *p = w->blob + (size_t) cs * lo.stride;

      memset (w->blob, 0, (size_t) lo.stride * lo.count);
      memcpy (p + lo.off_rwlock, &rwlock, 4);
      memcpy (p + lo.off_owner, &owner, 8);
      memcpy (p + lo.off_tran, &tran, 4);
      g_now += 1.0;
      live_accumulate (w, &lo);
    }
  CHECK (w->nos == OS_MAX, "%d OS entries (want %d)", w->nos, OS_MAX);
  for (j = 0; j < w->nos; j++)
    {
      int k0 = w->os[j].slot * 18 + w->os[j].cs;

      CHECK (k0 < OS_MAX && w->os[j].tid == 1000 + w->os[j].slot && w->os[j].samples == 1,
	     "entry %d: slot %d cs %d tid %d samples %d (a pair of its own, read once)", j, w->os[j].slot,
	     w->os[j].cs, w->os[j].tid, w->os[j].samples);
    }
  memset (rows, 0, sizeof (rows));
  for (k = 0; k < lo.count; k++)
    {
      snprintf (rows[k].name, sizeof (rows[k].name), "CS_%d", k);
      rows[k].tran = -1;
    }
  view_capture (&lo, rows, w, 144.0);
  for (k = OS_MAX; k < 144; k++)
    {
      CHECK (view_os_at (k / 18, k % 18) == NULL, "pair %d (slot %d, CS %d) past the table given an entry", k, k / 18, k % 18);
    }
  CHECK (view_os_at (0, 0) != NULL && view_os_at (0, 0)->cs == 0, "a kept pair not found");
  live_win_free (w);
  printf ("t42 PASS: a full OS table (144 pairs, %d kept): the rest are not known, no pair given another's entry\n", OS_MAX);
  return 0;
}
