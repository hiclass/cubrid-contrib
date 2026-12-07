/*
 * t38: a waiter chain walked from a head that left the queue meanwhile is
 * not kept (no server).  CS 0's writers queue starts at thread A.  While
 * the walk runs, CS 0 serves A, and A waits on another CS: its link leads
 * into that CS's queue (thread C).  The walk then gives A, C - C never
 * waited on CS 0.  Read again after the walk, CS 0's head is no longer A:
 * the chain is dropped (and walked afresh later).  When the head is still
 * A the chain is kept.  The walk and the heads read again are replaced
 * (ld --wrap); the CS image is this test's.
 */
#include "../src/ctv_sampler.c"

#define HEAD_A 0x7f000000a000ULL
#define HEAD_B 0x7f000000b000ULL

static double g_now = 100.0;
static int g_moved, g_reread;

double
__wrap_mono_s (void)
{
  return g_now;
}

/* the walk from A: A (tran 5), then C (tran 7) of the other queue */
int
__wrap_thr_waiters_mem2 (uint64_t head, uint64_t head2, int *idx, int *tran, int max, uint64_t anchor_at)
{
  (void) head2;
  (void) anchor_at;
  if (head != HEAD_A || max < 2)
    {
      return 0;
    }
  idx[0] = 10;
  idx[1] = 30;
  if (tran != NULL)
    {
      tran[0] = 5;
      tran[1] = 7;
    }
  return 2;
}

int
__wrap_cs_queues_now (uint64_t cs_base, const CS_LAYOUT * l, int i, uint64_t * head, uint64_t * head2)
{
  (void) cs_base;
  (void) l;
  (void) i;
  g_reread++;
  *head = g_moved ? HEAD_B : HEAD_A;	/* A served: B heads the queue now */
  *head2 = 0;
  return 0;
}

#define CHECK(c, ...) do { if (!(c)) { printf ("t38 FAIL: " __VA_ARGS__); printf ("\n"); return 1; } } while (0)

static int
waits_of (const LIVE_WIN * w, int tran)
{
  int k, n = 0;

  for (k = 0; k < w->st.nact; k++)
    {
      n += w->st.act[k].kind == ACT_WAIT && w->st.act[k].tran == tran ? w->st.act[k].samples : 0;
    }
  return n;
}

int
main (void)
{
  CS_LAYOUT lo;
  LIVE_WIN *w;
  uint64_t a = HEAD_A;
  uint32_t ww = 2;

  memset (&lo, 0, sizeof (lo));
  lo.stride = 160;
  lo.count = 2;
  lo.off_stats = 152;
  lo.off_rwlock = 56;
  lo.off_owner = 136;
  lo.off_pq = 120;
  lo.off_wq = 128;
  lo.off_tran = 144;
  w = live_win_new (lo.count, lo.stride, 100, 1);
  w->no_disk = 1;
  w->cs_base = (uint64_t) (uintptr_t) w->blob;
  /* CS 0: free now, two writers waiting, queue head A */
  memset (w->blob, 0, (size_t) lo.stride * lo.count);
  memcpy (w->blob + lo.off_rwlock + 8, &ww, 4);
  memcpy (w->blob + lo.off_wq, &a, 8);

  /* 1: the head moved while the walk ran */
  live_win_reset (w, lo.count);
  g_moved = 1;
  live_accumulate (w, &lo);
  CHECK (g_reread == 1, "the heads are not read again after a walk (%d reads)", g_reread);
  CHECK (w->ch_n[0] == 0 && waits_of (w, 7) == 0 && waits_of (w, 5) == 0,
	 "a chain walked from a head that left: %d hops kept, tran 7 charged %d, tran 5 %d",
	 w->ch_n[0], waits_of (w, 7), waits_of (w, 5));
  CHECK (w->wq_last[0] == 0, "the dropped head is not walked again");

  /* 2: the head is still A: the chain is kept and charged */
  live_win_reset (w, lo.count);
  g_moved = 0;
  g_now += 1.0;
  live_accumulate (w, &lo);
  CHECK (w->ch_n[0] == 2 && waits_of (w, 5) == 1 && waits_of (w, 7) == 1,
	 "an unchanged head: %d hops, tran 5 %d, tran 7 %d", w->ch_n[0], waits_of (w, 5), waits_of (w, 7));
  live_win_free (w);
  printf ("t38 PASS: a chain walked from a head that left the queue meanwhile is dropped (walked afresh later); an unchanged head keeps it\n");
  return 0;
}
