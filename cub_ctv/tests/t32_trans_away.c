/* t32: `--trans -i` and a transaction table that is away for a while
 * (no server).  The live loop runs on the table alone; the window capture
 * is replaced by a script of table states, and the "server" is a child
 * process the test starts and ends.
 *   1 table there, away for three windows (a restart rebuilding it), there
 *     again: every window is shown - "unavailable" while away - and the run
 *     goes on until it is stopped (exit 0)
 *   2 no table at the start (attached during a boot), then there: the run
 *     does not end at the start
 *   3 the server ends while the table is there: the run ends, "server
 *     gone", exit 1 - the one way it ends by itself
 *   4 the server is killed and not reaped (a zombie: /proc/<pid> stays):
 *     the run ends the same
 *   5 another process takes the pid (its start time differs): the same
 *   6 an [r] record whose close fails at the end (a full disk, an NFS or
 *     quota error reported at close): said once, not dropped silently
 *   7 the server's memory grows by 64MB (its stat line changes in other
 *     fields): the run goes on - only the start time tells a new process;
 *     and proc_state_start gives field 22 of /proc/<pid>/stat, read here
 *     independently, unchanged by such a growth */
#include <sys/mman.h>
#include "../src/ctv_live.c"
#include <sys/wait.h>
#include <sys/prctl.h>

static double g_now = 1000.0;
static const char *g_script;	/* 'T' table there, '-' away, 'X' the server ends */
static int g_win, g_server, g_reused, g_rec;

int __real_view_record_active (void);
int __real_view_record_close (void);
int
__wrap_view_record_active (void)
{
  return g_rec ? 1 : __real_view_record_active ();
}

int
__wrap_view_record_close (void)
{
  return g_rec ? -1 : __real_view_record_close ();
}

int __real_proc_state_start (int pid, char *state, unsigned long long *start);
int
__wrap_proc_state_start (int pid, char *state, unsigned long long *start)
{
  int rc = __real_proc_state_start (pid, state, start);

  *start += (unsigned long long) g_reused;	/* 'R': the pid now names another process */
  return rc;
}

double
__wrap_mono_s (void)
{
  return g_now;
}

void
__wrap_sleep_until (double t)
{
  g_now = t > g_now ? t : g_now;
}

int
__wrap_term_stop_requested (void)
{
  return g_script[g_win] == '\0';	/* the script done: as a Ctrl-C */
}

void
__wrap_view_capture_trans (double dt)
{
  char c = g_script[g_win] != '\0' ? g_script[g_win] : 'T';

  if (c == 'X' && g_server > 0)
    {
      kill (g_server, SIGKILL);
      waitpid (g_server, NULL, 0);	/* reaped: /proc/<pid> is gone */
      g_server = 0;
    }
  if (c == 'Z' && g_server > 0)
    {
      siginfo_t si;

      kill (g_server, SIGKILL);	/* not reaped: a zombie */
      (void) waitid (P_PID, (id_t) g_server, &si, WEXITED | WNOWAIT);
    }
  if (c == 'R')
    {
      g_reused = 1;
    }
  if (c == 'M' && g_server > 0)
    {
      kill (g_server, SIGUSR1);
      usleep (300000);		/* the 64MB mapped and touched */
    }
  view.ts = 0;
  view.dt = dt;
  view.st.samples = 0;
  view.tran_avail = c != '-';
  view.ntran = 0;
  view.nident = 0;
  tran_refused = c == '-' ? "I-6 all_tdes not present now" : NULL;
  g_win++;
}

/* scene 7: the "server" maps and touches 64MB */
static void
grow (int sig)
{
  char *m = mmap (NULL, 64 << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

  (void) sig;
  if (m != MAP_FAILED)
    {
      memset (m, 1, 64 << 20);
    }
}

/* field 22 (starttime) of /proc/<pid>/stat, counted here on its own */
static unsigned long long
stat_field22 (int pid)
{
  char path[64], buf[1024], *p;
  FILE *f;
  int k;

  snprintf (path, sizeof (path), "/proc/%d/stat", pid);
  if ((f = fopen (path, "r")) == NULL || fgets (buf, sizeof (buf), f) == NULL)
    {
      return 0;
    }
  fclose (f);
  p = strrchr (buf, ')') + 2;	/* field 3, the state */
  for (k = 3; k < 22 && p != NULL; k++)
    {
      p = strchr (p, ' ');
      p = p != NULL ? p + 1 : NULL;
    }
  return p != NULL ? strtoull (p, NULL, 10) : 0;
}

/* runs the loop in a child: its stdout to out, its exit status back */
static int
run (const char *script, char *out, size_t n)
{
  int fd[2], st;
  pid_t pid;
  ssize_t got = 0, k;

  if (pipe (fd) != 0)
    {
      return -1;
    }
  pid = fork ();
  if (pid == 0)
    {
      VIEW_HDR h;

      dup2 (fd[1], 1);
      dup2 (fd[1], 2);
      close (fd[0]);
      g_server = fork ();
      if (g_server == 0)
	{
	  signal (SIGUSR1, grow);
	  /* not holding the pipe, and gone with the run (it ends by itself in
	   * scene 5 with the "server" still there) */
	  close (1);
	  close (2);
	  prctl (PR_SET_PDEATHSIG, SIGKILL);
	  for (;;)
	    {
	      pause ();		/* a SIGUSR1 (scene 7) returns here: go on waiting */
	    }
	}
      memset (&h, 0, sizeof (h));
      h.pid = g_server;
      h.live = 1;
      h.hz = 100;
      h.interval = 1.0;
      h.lo.count = 1;
      h.lo.stride = 160;
      snprintf (h.db, sizeof (h.db), "t32");
      g_script = script;
      g_win = 0;
      g_reused = 0;
      st = live_mode (0, &h, 0, 1, NULL, 1);
      if (g_server > 0)
	{
	  kill (g_server, SIGKILL);
	  waitpid (g_server, NULL, 0);
	}
      fflush (stdout);
      _exit (st);
    }
  close (fd[1]);
  while ((k = read (fd[0], out + got, n - 1 - (size_t) got)) > 0)
    {
      got += k;
    }
  out[got] = '\0';
  close (fd[0]);
  waitpid (pid, &st, 0);
  return WIFEXITED (st) ? WEXITSTATUS (st) : 128 + WTERMSIG (st);
}

static int
count (const char *s, const char *what)
{
  int n = 0;

  while ((s = strstr (s, what)) != NULL)
    {
      n++;
      s++;
    }
  return n;
}

#define CHECK(c, ...) do { if (!(c)) { printf ("t32 FAIL: " __VA_ARGS__); printf ("\n%s\n", out); return 1; } } while (0)

int
main (void)
{
  static char out[1 << 16];
  const char *away = "transaction table unavailable: I-6 all_tdes not present now";
  int rc;

  setenv ("LANG", "C", 1);
  /* 1: the startup capture, then windows T T - - - T T */
  rc = run ("TTT---TT", out, sizeof (out));
  CHECK (rc == 0, "1: a table away for three windows ended the run (exit %d)", rc);
  CHECK (count (out, "--- ") == 7, "1: %d windows shown, want 7", count (out, "--- "));
  CHECK (count (out, away) == 3, "1: 'unavailable' shown %d times, want 3", count (out, away));
  CHECK (strstr (out, "server gone") == NULL, "1: said the server is gone");

  /* 2: no table at the start, then there */
  rc = run ("--TT", out, sizeof (out));
  CHECK (rc == 0, "2: no table at the start ended the run (exit %d)", rc);
  CHECK (count (out, away) == 2 && count (out, "--- ") == 4, "2: %d unavailable, %d windows (want 2, 4: the startup one shown too)",
	 count (out, away), count (out, "--- "));

  /* 3: the server ends */
  rc = run ("TTXTT", out, sizeof (out));
  CHECK (rc == 1, "3: the server ended, exit %d (want 1)", rc);
  CHECK (strstr (out, "target read failed (server gone?)") != NULL, "3: no 'server gone'");
  CHECK (count (out, away) == 0, "3: the end shown as a table away");

  /* 4: a zombie */
  rc = run ("TTZTT", out, sizeof (out));
  CHECK (rc == 1 && strstr (out, "target read failed (server gone?)") != NULL, "4: a zombie server: exit %d (want 1, server gone)", rc);
  /* 5: the pid taken by another process */
  rc = run ("TTRTT", out, sizeof (out));
  CHECK (rc == 1 && strstr (out, "target read failed (server gone?)") != NULL, "5: a reused pid: exit %d (want 1, server gone)", rc);

  /* 7: memory grows, the same process */
  rc = run ("TTMTT", out, sizeof (out));
  CHECK (rc == 0 && strstr (out, "server gone") == NULL, "7: the server's memory grew and the run ended (exit %d)", rc);
  {
    char st;
    unsigned long long s1 = 0, s2 = 0, f22 = stat_field22 (getpid ());
    char *m;

    CHECK (__real_proc_state_start (getpid (), &st, &s1) == 0 && s1 == f22 && f22 != 0,
	   "7: proc_state_start gives %llu, field 22 (starttime) is %llu", s1, f22);
    m = mmap (NULL, 64 << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK (m != MAP_FAILED, "7: mmap");
    memset (m, 1, 64 << 20);
    CHECK (__real_proc_state_start (getpid (), &st, &s2) == 0 && s2 == s1,
	   "7: the start time changed with 64MB more memory: %llu -> %llu", s1, s2);
    munmap (m, 64 << 20);
  }

  /* 6: the [r] record's close fails at the end of the run */
  {
    LIVE_RUN r;
    int fd[2], save = dup (2);
    ssize_t got;

    memset (&r, 0, sizeof (r));
    r.w = live_win_new (1, 160, 1, 1);
    snprintf (r.recname, sizeof (r.recname), "4242_t32_20261207-101010.ctv");
    CHECK (pipe (fd) == 0, "6: pipe");
    dup2 (fd[1], 2);
    g_rec = 1;
    run_finish (&r);
    g_rec = 0;
    fflush (stderr);
    dup2 (save, 2);
    close (fd[1]);
    got = read (fd[0], out, sizeof (out) - 1);
    out[got > 0 ? got : 0] = '\0';
    close (fd[0]);
    CHECK (strstr (out, "record 4242_t32_20261207-101010.ctv may be incomplete: its last write failed") != NULL,
	   "6: an [r] record that failed at close is not reported");
  }
  printf ("t32 PASS: --trans -i shows a table away (restart) and goes on, from the start too; "
	  "only a server that ends (also as a zombie, or its pid reused) ends the run, not one whose memory grows; an [r] record failing at close is said\n");
  return 0;
}
