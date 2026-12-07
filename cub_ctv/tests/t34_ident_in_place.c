/* t34 (A): a client whose DB user changes in place is followed the next
 * window (no server; the test reads itself).  A broker CAS that stays
 * connected serves the next client with au_login: the same transaction
 * slot and client pid, only the user string changes.  A string kept in
 * the heap (old ABI always, new ABI past 15 bytes) can change with its
 * pointer and length unchanged, so the CLIENTIDS bytes do not show it. */
#include "../src/ctv_tran.c"
#include <sys/mman.h>

#define TDES_BYTES 1024
#define OFF_TI 16
#define CID_OFF 128
#define SLOTS 8

#define CHECK(c, ...) do { if (!(c)) { printf ("t34 FAIL: " __VA_ARGS__); printf ("\n"); return 1; } } while (0)

static unsigned char *pool;
static uint64_t *arr;

static void
put_u64 (unsigned char *p, uint64_t v)
{
  memcpy (p, &v, 8);
}

/* new ABI std::string at o: in the local buffer when short, else s */
static void
sso_at (unsigned char *o, const char *s, char *heap)
{
  size_t n = strlen (s);

  if (heap == NULL)
    {
      put_u64 (o, (uint64_t) (uintptr_t) (o + SSO_LOCAL_OFF));
      memcpy (o + SSO_LOCAL_OFF, s, n + 1);
    }
  else
    {
      strcpy (heap, s);
      put_u64 (o, (uint64_t) (uintptr_t) heap);
      put_u64 (o + SSO_LOCAL_OFF, 31);	/* capacity */
    }
  put_u64 (o + 8, n);
}

/* old ABI std::string at o: a char* to data after _Rep{len, cap, ref} */
static void
cow_at (unsigned char *o, const char *s, unsigned char *rep)
{
  int64_t len = (int64_t) strlen (s), cap = 31;
  int32_t ref = 0;

  memcpy (rep, &len, 8);
  memcpy (rep + 8, &cap, 8);
  memcpy (rep + 16, &ref, 4);
  strcpy ((char *) rep + COW_REP_LEN, s);
  put_u64 (o, (uint64_t) (uintptr_t) (rep + COW_REP_LEN));
}

static int
decode (int t, TRAN_IDENT * id)
{
  int32_t trid;

  tran_identity_prefetch ();
  return tran_identity_cached (t, id, &trid);
}

static int
run (int stride)
{
  unsigned char *d = pool + 5 * TDES_BYTES, *c = d + CID_OFF;
  static char heap[64];
  static unsigned char rep[6][64];
  const char *s[6] = { "", "LONGUSERNAME_ALICE", "cub_cas", "cubrid", "brokerhost", "10.0.0.5" };
  int32_t ti = 5, trid = 101, pid = 4242;
  TRAN_IDENT id;
  int k;

  memset (d, 0, TDES_BYTES);
  memcpy (d + OFF_TI, &ti, 4);
  memcpy (d + OFF_TI + 4, &trid, 4);
  for (k = 0; k < 6; k++)
    {
      if (stride == COW_STRIDE)
	{
	  cow_at (c + k * stride, s[k], rep[k]);
	}
      else
	{
	  sso_at (c + k * stride, s[k], k == 1 ? heap : NULL);
	}
    }
  memcpy (c + 6 * stride, &pid, 4);
  memset (&tran_geom, 0, sizeof (tran_geom));
  tran_geom.all_tdes = (uint64_t) (uintptr_t) arr;
  tran_geom.ntran = SLOTS;
  tran_geom.off_ti = OFF_TI;
  tran_geom.has_trid = 1;
  tran_geom.cid_off = CID_OFF;
  tran_geom.cid_stride = stride;
  for (k = 0; k < ident_cache_n; k++)
    {
      free (ident_cache[k].key);	/* a new geometry: the cache starts over */
      ident_cache[k].key = NULL;
    }
  ident_cache_n = -1;
  CHECK (decode (5, &id) == 0 && strcmp (id.user, "LONGUSERNAME_ALICE") == 0 && id.cpid == 4242,
	 "%s: slot 5 not decoded (user '%s')", stride == COW_STRIDE ? "cow" : "sso", id.user);
  /* the next client of the same CAS logs in as another user: the string
   * body changes in place, same length, same pointer */
  if (stride == COW_STRIDE)
    {
      memcpy (rep[1] + COW_REP_LEN, "LONGUSERNAME_BOBBY", 18);
    }
  else
    {
      memcpy (heap, "LONGUSERNAME_BOBBY", 18);
    }
  CHECK (decode (5, &id) == 0 && strcmp (id.user, "LONGUSERNAME_BOBBY") == 0,
	 "%s: a user changed in place is still shown as '%s' the next window",
	 stride == COW_STRIDE ? "cow" : "sso", id.user);
  /* a short string in the local buffer (new ABI) is in the bytes compared */
  if (stride == SSO_STRIDE)
    {
      sso_at (c + 2 * stride, "csql", NULL);
      CHECK (decode (5, &id) == 0 && strcmp (id.program, "csql") == 0, "sso: a local string change missed");
    }
  return 0;
}

int
main (void)
{
  int k;

  pool = mmap (NULL, (size_t) SLOTS * TDES_BYTES, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  arr = mmap (NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  for (k = 0; k < SLOTS; k++)
    {
      int32_t ti = k, trid = k == 5 ? 101 : -1;

      arr[k] = (uint64_t) (uintptr_t) (pool + (size_t) k * TDES_BYTES);
      memcpy (pool + (size_t) k * TDES_BYTES + OFF_TI, &ti, 4);
      memcpy (pool + (size_t) k * TDES_BYTES + OFF_TI + 4, &trid, 4);
    }
  CHECK (mem_open (getpid ()) == 0, "cannot read this process");
  if (run (SSO_STRIDE) != 0 || run (COW_STRIDE) != 0)
    {
      return 1;
    }
  printf ("t34 PASS (A): a DB user changed in place (heap string, same length and pointer) is decoded the next window, old and new ABI\n");
  return 0;
}
