/* t41: the thread entry count taken short (no server; the test reads
 * itself).  The engine numbers its entries after allocating the array; a
 * probe in between counts only those numbered (here 4 of 8).  What the
 * tool then does with a thread in an entry past the count: no slot (not
 * another thread's), its wait chain cut there (no hop past it, no memory
 * read outside the counted entries' buffers - the sanitizer run checks),
 * no OS thread id.  Nothing wrong is shown; that thread is "not known".
 * Also thr_slot_is: a slot's thread is still the one whose pthread_t is
 * looked up only while the OS tid inside that pthread is the slot's (a
 * pthread_t glibc gave again to a new thread is not). */
#include "../src/ctv_thr.c"

#define STRIDE 256
#define N_ALL 8
#define N_COUNTED 4
#define OFF_ID 8
#define OFF_RESUME 40
#define OFF_STATUS 44
#define OFF_NEXT 48

#define CHECK(c, ...) do { if (!(c)) { printf ("t41 FAIL: " __VA_ARGS__); printf ("\n"); return 1; } } while (0)

static unsigned char arr[N_ALL * STRIDE] __attribute__((aligned (64)));
static int32_t pth[N_ALL][16];	/* struct pthread stand-ins: the tid at +16 */

static uint64_t
ent (int k)
{
  return (uint64_t) (uintptr_t) (arr + (size_t) k * STRIDE);
}

int
main (void)
{
  int k, idx[8], tran[8], n;

  for (k = 0; k < N_ALL; k++)
    {
      unsigned char *e = arr + (size_t) k * STRIDE;
      int32_t index = k + 1, tr = 10 + k, status = TS_WAIT, code = 9;
      uint64_t mid = (uint64_t) (uintptr_t) pth[k];

      memcpy (e, &index, 4);
      memcpy (e + OFF_ID, &mid, 8);
      memcpy (e + 28, &tr, 4);
      memcpy (e + OFF_RESUME, &code, 4);
      memcpy (e + OFF_STATUS, &status, 4);
    }
  /* the queue: 2 -> 3 -> 6 (6 is past the count) */
  {
    uint64_t n3 = ent (3), n6 = ent (6);

    memcpy (arr + 2 * STRIDE + OFF_NEXT, &n3, 8);
    memcpy (arr + 3 * STRIDE + OFF_NEXT, &n6, 8);
  }
  CHECK (mem_open (getpid ()) == 0, "cannot read this process");
  thr_geom.base = ent (0);
  thr_geom.stride = STRIDE;
  thr_geom.count = N_COUNTED;	/* the probe saw 4 numbered entries */
  thr_geom.off_index = 0;
  thr_geom.has_id = 1;
  thr_geom.off_id = OFF_ID;
  thr_geom.has_tran = 1;
  thr_geom.off_tran = 28;
  thr_geom.has_resume = 1;
  thr_geom.off_resume = OFF_RESUME;
  thr_geom.has_status = 1;
  thr_geom.off_status = OFF_STATUS;
  thr_geom.has_next = 1;
  thr_geom.off_next = OFF_NEXT;
  CHECK (thr_ids_load (NULL) == 0, "m_id table not built");
  CHECK (thr_index_of_tid_mem ((uint64_t) (uintptr_t) pth[2]) == 2, "a counted thread not found");
  CHECK (thr_index_of_tid_mem ((uint64_t) (uintptr_t) pth[6]) == -1,
	 "a thread past the count given slot %d", thr_index_of_tid_mem ((uint64_t) (uintptr_t) pth[6]));
  CHECK (slot_of_ptr (ent (6)) == -1, "an entry past the count taken as a slot");
  n = thr_waiters_mem (ent (2), idx, tran, 8, 0);
  CHECK (n == 2 && idx[0] == 2 && idx[1] == 3 && tran[0] == 12 && tran[1] == 13,
	 "the chain 2 -> 3 -> (6 past the count): %d hops", n);
  CHECK (thr_tid_of (6) == 0, "an OS tid for a slot past the count");
  /* thr_slot_is */
  thr_geom.has_tid = 1;
  thr_geom.off_tid = 16 * 0 + 4 * 4;
  for (k = 0; k < N_ALL; k++)
    {
      pth[k][4] = 1000 + k;
    }
  thr_tids = calloc (N_COUNTED, sizeof (int));
  for (k = 0; k < N_COUNTED; k++)
    {
      thr_tids[k] = 1000 + k;
    }
  thr_ntasks = 5;
  CHECK (thr_slot_is (2, (uint64_t) (uintptr_t) pth[2]) == 1 && thr_ntasks == 5, "the slot's own thread refused");
  pth[2][4] = 7777;		/* the pthread_t given to a new thread */
  CHECK (thr_slot_is (2, (uint64_t) (uintptr_t) pth[2]) == 0, "a pthread_t given to a new thread taken as the slot's");
  CHECK (thr_ntasks == -1 && thr_ids_at == 0, "no rebuild asked after a mismatch");
  thr_tids[2] = 0;
  CHECK (thr_slot_is (2, (uint64_t) (uintptr_t) pth[2]) == 1, "an unknown tid refused (cannot be told)");
  thr_geom.has_tid = 0;
  CHECK (thr_slot_is (3, (uint64_t) (uintptr_t) pth[3]) == 1, "no tid field: refused");
  printf ("t41 PASS: a thread past a short entry count: no slot, its chain cut before it, no OS tid; nothing shown wrong;"
	  " a slot whose pthread_t now holds another tid is not that thread (tables rebuilt next)\n");
  return 0;
}
