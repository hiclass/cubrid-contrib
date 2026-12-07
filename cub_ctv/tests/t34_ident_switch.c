/* t34 (B): the user of a client changed in place during a window (same
 * slot, same client pid) is not shown as the one that did the window's
 * activity: the identity of the window start is kept in a J line and the
 * replay marks the change, live and replay alike (no server). */
#include "../src/ctv_sampler.c"

static const char *g_user = "ALICE";

int
__wrap_tran_identity_cached (int t, TRAN_IDENT * id, int32_t * trid)
{
  if (t != 5)
    {
      return -1;
    }
  memset (id, 0, sizeof (*id));
  snprintf (id->user, sizeof (id->user), "%s", g_user);
  snprintf (id->program, sizeof (id->program), "cub_cas");
  snprintf (id->host, sizeof (id->host), "brokerhost");
  id->cpid = 4242;
  if (trid != NULL)
    {
      *trid = 101;
    }
  return 0;
}

#define CHECK(c, ...) do { if (!(c)) { printf ("t34 FAIL: " __VA_ARGS__); printf ("\n"); return 1; } } while (0)

static void
window (LIVE_WIN * w, CS_LAYOUT * lo, CS_ROW * rows, const char *user, int held)
{
  int k;

  live_win_reset (w, lo->count);
  for (k = 0; k < 10; k++)
    {
      if (held)
	{
	  act_add (w, 0, ACT_HELD, 5, 7, 4242);
	}
      w->st.samples++;
    }
  g_user = user;
  view_capture (lo, rows, w, 1.0);
  view_record_frame ();
}

int
main (int argc, char **argv)
{
  CS_LAYOUT lo;
  CS_ROW rows[2];
  VIEW_HDR h;
  LIVE_WIN *w;
  TRAN_IDENT id, was;
  char buf[256];
  int i;

  if (argc != 3)
    {
      return 2;
    }
  memset (&lo, 0, sizeof (lo));
  lo.stride = 160;
  lo.count = 2;
  lo.off_stats = 152;
  memset (rows, 0, sizeof (rows));
  for (i = 0; i < 2; i++)
    {
      snprintf (rows[i].name, sizeof (rows[i].name), "CS_%d", i);
      rows[i].tran = -1;
      rows[i].has_stats = 1;
    }
  if (strcmp (argv[1], "record") == 0)
    {
      tran_geom.all_tdes = 1;
      tran_geom.ntran = 8;
      tran_geom.cid_stride = COW_STRIDE;
      tran_geom.has_trid = 1;
      memset (&h, 0, sizeof (h));
      h.lo = lo;
      snprintf (h.db, sizeof (h.db), "t34");
      if (view_record_open (argv[2], &h, 0) != 0)
	{
	  return 1;
	}
      w = live_win_new (lo.count, lo.stride, 1, 1);
      w->no_disk = 1;
      window (w, &lo, rows, "ALICE", 0);	/* ALICE at the window end */
      window (w, &lo, rows, "BOB", 1);	/* held in the window; BOB at its end */
      window (w, &lo, rows, "BOB", 1);	/* BOB all along */
      live_win_free (w);
      return view_record_close () != 0;
    }
  view_replay_open (argv[2], &h);
  CHECK (view_replay_next () == 0 && view_replay_next () == 0, "frames 1-2 do not replay");
  CHECK (view_identity_seen (5, 4242, &id, NULL) == 3 && strcmp (id.user, "BOB") == 0,
	 "frame 2: the activity of a client whose user changed is given the user at the window end (%s) as fact",
	 id.user);
  CHECK (view_identity_was (5, 4242, &was) == 0 && strcmp (was.user, "ALICE") == 0,
	 "frame 2: the user at the window start not kept");
  tran_text (5, 4242, TRAN_TEXT_SHORT, buf, sizeof (buf));
  CHECK (strstr (buf, "ALICE") != NULL && strstr (buf, "BOB") != NULL, "frame 2: the text does not show both users: '%s'", buf);
  CHECK (view_replay_next () == 0 && view_identity_seen (5, 4242, &id, NULL) == 0, "frame 3: an unchanged user marked as changed");
  printf ("t34 PASS (B): a user changed in place in the window: the window start's identity kept (J) and shown with the end's; unchanged next window\n");
  return 0;
}
