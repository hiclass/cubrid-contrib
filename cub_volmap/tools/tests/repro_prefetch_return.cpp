/*
 * Copyright 2016 CUBRID Corporation
 *
 *  Licensed under the Apache License, Version 2.0 (the "License");
 *  you may not use this file except in compliance with the License.
 *  You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 *  Unless required by applicable law or agreed to in writing, software
 *  distributed under the License is distributed on an "AS IS" BASIS,
 *  WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 *  See the License for the specific language governing permissions and
 *  limitations under the License.
 */

/* repro_prefetch_return.cpp - the progressive scan gives back every page it asked the kernel to
 * read ahead: after each sector, and at every early way out (stop flag, time limit, budget). */

#include "scratch_dir.hpp"

#include "core/Options.hpp"
#include "ondisk/CubridHeaders.hpp"
#include "storage/FileDiscovery.hpp"
#include "storage/FileRegistry.hpp"
#include "storage/VolumeRepository.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <map>
#include <set>
#include <string>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <utility>
#include <vector>

using namespace cub_volmap;

namespace
{
  constexpr int kPgSz = 16384;
  constexpr off_t kSectBytes = static_cast<off_t> (kSectNPages) * kPgSz;

  std::atomic<bool> gStop{false};
  bool gHook = false;
  bool gSlowClock = false;		/* every look at the clock costs a second */
  long gOps = 0;
  long gStopAt = -1;
  long gAsked = 0;			/* ranges read ahead */
  long gGivenBack = 0;			/* ranges returned */
  int gFailures = 0;
  std::map<ino_t, std::set<off_t>> gAhead;	/* sectors read ahead and not returned yet */
  std::pair<ino_t, off_t> gLastRead{0, -1};

  std::set<ino_t> gReadInodes;		/* files a page was read from */
  std::set<ino_t> gReturnedInodes;	/* files told to give pages back */

  void fail (const char *msg, ino_t ino, off_t sect)
  {
    if (gFailures++ < 10)
      {
	std::fprintf (stderr, "FAIL %s (inode %lu sector %ld, stop at %ld)\n", msg, static_cast<unsigned long> (ino),
		      static_cast<long> (sect), gStopAt);
      }
  }

  void countOp ()
  {
    if (++gOps == gStopAt)
      {
	gStop.store (true);
      }
  }

  bool hookedInode (int fd, ino_t &ino)
  {
    struct stat st;
    if (!gHook || fstat (fd, &st) != 0 || !S_ISREG (st.st_mode))
      {
	return false;
      }
    ino = st.st_ino;
    return true;
  }
} // namespace

extern "C" ssize_t pread (int fd, void *buf, size_t n, off_t off)
{
  ino_t ino = 0;
  if (hookedInode (fd, ino))
    {
      const off_t sect = off / kSectBytes;
      const auto &ahead = gAhead[ino];
      if (!ahead.empty () && *ahead.begin () < sect)
	{
	  fail ("a sector was read before the one before it was returned", ino, *ahead.begin ());
	}
      gLastRead = {ino, sect};
      gReadInodes.insert (ino);
      countOp ();
    }
  return syscall (SYS_pread64, fd, buf, n, off);
}

extern "C" ssize_t pread64 (int fd, void *buf, size_t n, off_t off)
{
  return pread (fd, buf, n, off);
}

extern "C" int posix_fadvise (int fd, off_t off, off_t, int advice)
{
  ino_t ino = 0;
  if (hookedInode (fd, ino))
    {
      const off_t sect = off / kSectBytes;
      if (advice == POSIX_FADV_WILLNEED)
	{
	  gAsked++;
	  if (!gAhead[ino].insert (sect).second)
	    {
	      fail ("read ahead twice", ino, sect);
	    }
	}
      else if (advice == POSIX_FADV_DONTNEED)
	{
	  gGivenBack++;
	  gReturnedInodes.insert (ino);
	  /* Sector 0 holds only system pages at its start, so it is returned without being read. */
	  if (gAhead[ino].erase (sect) == 0 && sect != 0 && gLastRead != std::make_pair (ino, sect))
	    {
	      fail ("returned a sector of this file that was not asked for", ino, sect);
	    }
	}
      countOp ();
    }
  return 0;
}

/* Nothing is in the page cache. */
extern "C" int mincore (void *, size_t len, unsigned char *vec) noexcept
{
  std::memset (vec, 0, (len + 4095) / 4096);
  return 0;
}

extern "C" int clock_gettime (clockid_t id, struct timespec *ts) noexcept
{
  static time_t extra = 0;
  const long rc = syscall (SYS_clock_gettime, id, ts);
  if (gSlowClock && id == CLOCK_MONOTONIC)
    {
      ts->tv_sec += ++extra;
    }
  return static_cast<int> (rc);
}

namespace
{
  void put (int fd, const void *buf, size_t len, off_t off)
  {
    if (pwrite (fd, buf, len, off) != static_cast<ssize_t> (len))
      {
	std::perror ("pwrite");
	std::exit (2);
      }
  }

  /* Every sector is reserved and none has an owner. */
  void writeVol (const std::string &path, int volid, int nsect)
  {
    const int fd = open (path.c_str (), O_CREAT | O_TRUNC | O_RDWR, 0644);
    if (fd < 0 || ftruncate (fd, nsect * kSectBytes) != 0)
      {
	std::perror (path.c_str ());
	std::exit (2);
      }
    const int prv = userAreaOffset ();
    std::vector<char> page (kPgSz, 0);
    auto *vh = reinterpret_cast<DISK_VOLUME_HEADER *> (page.data () + prv);
    std::memcpy (vh->magic, CUBRID_MAGIC_DATABASE_VOLUME, std::strlen (CUBRID_MAGIC_DATABASE_VOLUME));
    vh->iopagesize = kPgSz;
    vh->volid = static_cast<INT16> (volid);
    vh->purpose = DB_PERMANENT_DATA_PURPOSE;
    vh->sect_npgs = kSectNPages;
    vh->nsect_total = nsect;
    vh->stab_npages = 1;
    vh->stab_first_page = 1;
    vh->sys_lastpage = 1;
    vh->next_volid = NULL_VOLID;
    put (fd, page.data (), kPgSz, 0);
    std::fill (page.begin (), page.end (), 0);
    for (int s = 0; s < nsect; s++)
      {
	page[static_cast<size_t> (prv + s / 8)] |= static_cast<char> (1 << (s % 8));
      }
    put (fd, page.data (), kPgSz, kPgSz);
    close (fd);
  }

  /* Just enough of an active log to tell the release. */
  void writeLog (const std::string &path)
  {
    const int fd = open (path.c_str (), O_CREAT | O_TRUNC | O_RDWR, 0644);
    std::vector<char> buf (512, 0);
    std::memcpy (buf.data (), "CUBRID/LogActive", 16);
    std::memcpy (buf.data () + 32, "11.5.0", 7);
    const INT16 pageSize = kPgSz;
    std::memcpy (buf.data () + 52, &pageSize, sizeof (pageSize));
    std::memcpy (buf.data () + 54, &pageSize, sizeof (pageSize));
    put (fd, buf.data (), buf.size (), 0);
    close (fd);
  }

  /* A page of a file table, alone or behind the file header; next is the page after it. */
  void writeTablePage (const std::string &path, INT16 volid, PAGEID pageid, bool header, VPID next)
  {
    const int prv = userAreaOffset ();
    std::vector<char> page (kPgSz, 0);
    auto *pr = reinterpret_cast<FILEIO_PAGE_RESERVED *> (page.data ());
    pr->pageid = pageid;
    pr->volid = volid;
    pr->ptype = PAGE_FTAB;
    int at = prv;
    if (header)
      {
	auto *fh = reinterpret_cast<FILE_HEADER *> (page.data () + prv);
	fh->type = FILE_HEAP;
	fh->self = {pageid, volid};
	fh->n_sector_total = 1;
	fh->n_page_total = 1;
	fh->offset_to_partial_ftab = sizeof (FILE_HEADER);
	fh->offset_to_full_ftab = -1;
	fh->offset_to_user_page_ftab = -1;
	at += static_cast<int> (sizeof (FILE_HEADER));
      }
    auto *ext = reinterpret_cast<FILE_EXTENSIBLE_DATA *> (page.data () + at);
    ext->max_size = 64;
    ext->size_of_item = static_cast<INT16> (sizeof (FILE_PARTIAL_SECTOR));
    ext->vpid_next = next;
    const int fd = open (path.c_str (), O_RDWR);
    put (fd, page.data (), kPgSz, static_cast<off_t> (pageid) * kPgSz);
    close (fd);
  }

  ino_t inodeOf (const std::string &path)
  {
    struct stat st{};
    return (stat (path.c_str (), &st) == 0) ? st.st_ino : 0;
  }

  struct Scan
  {
    VolumeRepository vols;
    FileRegistry files;
    FileDiscovery disc;

    explicit Scan (const std::string &vinf, int nvol = 2, bool pinned = true) : disc (vols, files, true, true)
    {
      Options opts;
      opts.dbArg = vinf;
      opts.noTracker = true;
      opts.fullSweep = true;
      if (!vols.resolveAndOpen (opts) || vols.count () != nvol)
	{
	  std::fprintf (stderr, "cannot open the test volumes\n");
	  std::exit (2);
	}
      if (pinned)
	{
	  vols.pinAllFds ();
	}
      gStop.store (false);
      disc.setStopFlag (&gStop);
      disc.beginProgressive ();
      gAhead.clear ();
      gOps = gAsked = gGivenBack = 0;
      gHook = true;
    }

    ~Scan () { gHook = false; }

    bool step (long budget, bool userIdle, bool ioBusy)
    {
      const bool done = disc.stepProgressive (budget, userIdle, true, ioBusy);
      for (const auto &f : gAhead)
	{
	  if (!f.second.empty ())
	    {
	      fail ("still read ahead when the slice returned", f.first, *f.second.begin ());
	    }
	}
      return done;
    }
  };

  void check (bool ok, const char *msg)
  {
    if (!ok)
      {
	gFailures++;
	std::fprintf (stderr, "FAIL %s (asked %ld, returned %ld)\n", msg, gAsked, gGivenBack);
      }
  }
} // namespace

int main ()
{
  const std::string base = makeScratchDir ("prefetch") + "/pfdb";
  const std::string vinf = base + "_vinf";
  writeVol (base, 0, 40);		/* more than one read-ahead window */
  writeVol (base + "_x001", 1, 6);
  writeLog (base + "_lgat");
  FILE *fp = std::fopen (vinf.c_str (), "w");
  if (fp == nullptr)
    {
      std::perror (vinf.c_str ());
      return 2;
    }
  std::fprintf (fp, "-2 %s_lgat\n0 %s\n1 %s_x001\n", base.c_str (), base.c_str (), base.c_str ());
  std::fclose (fp);

  /* Stop at every operation of the first pass and at a sample of the second one. */
  long runs = 0, total = 0;
  for (long k = 1; total == 0 || k <= total; k += (k < 200) ? 1 : 41)
    {
      gStopAt = (total == 0) ? -1 : k;
      Scan scan (vinf);
      for (int guard = 0; guard < 100 && !gStop.load () && !scan.step (192, true, false); guard++)
	{
	}
      if (total == 0)
	{
	  total = gOps;
	  check (gAsked > 46 && gGivenBack >= gAsked, "a complete scan reads ahead in both passes");
	  k = 0;
	}
      runs++;
    }
  gStopAt = -1;

  {
    Scan scan (vinf);
    gSlowClock = true;
    (void) scan.step (192, false, false);
    gSlowClock = false;
    check (gAsked >= 32 && gGivenBack == gAsked, "the time limit ends a slice in the middle of a window");
  }
  {
    Scan scan (vinf);
    (void) scan.step (192, true, false);
    const long before = gAsked;
    gSlowClock = true;
    (void) scan.step (192, true, false);
    gSlowClock = false;
    check (gAsked == before + 2, "the time limit ends a slice of the second pass after its first sector");
  }
  {
    Scan scan (vinf);
    (void) scan.step (5, true, true);
    check (gAsked == 0 && gGivenBack == 5, "without read-ahead each sector is returned after its read");
  }

  /* Without the worker threads only two volumes stay open. Reading the table of a file of vol 0 opens
   * the other two and closes vol 0 in the middle of its sector. */
  {
    const std::string b3 = makeScratchDir ("prefetch3") + "/pfdb";
    writeVol (b3, 0, 8);
    writeVol (b3 + "_x001", 1, 2);
    writeVol (b3 + "_x002", 2, 2);
    writeLog (b3 + "_lgat");
    writeTablePage (b3, 0, 2 * kSectNPages, true, {70, 1});
    writeTablePage (b3 + "_x001", 1, 70, false, {71, 2});
    writeTablePage (b3 + "_x002", 2, 71, false, {-1, -1});
    FILE *f3 = std::fopen ((b3 + "_vinf").c_str (), "w");
    std::fprintf (f3, "-2 %s_lgat\n0 %s\n1 %s_x001\n2 %s_x002\n", b3.c_str (), b3.c_str (), b3.c_str (), b3.c_str ());
    std::fclose (f3);
    Scan scan (b3 + "_vinf", 3, false);
    gReadInodes.clear ();
    gReturnedInodes.clear ();
    (void) scan.step (7, true, false);	/* the sectors of vol 0 only */
    check (gReadInodes.count (inodeOf (b3 + "_x002")) == 1, "the table chain reaches the third volume");
    check (gReturnedInodes == std::set<ino_t>{inodeOf (b3)}, "pages are given back to the volume they were read from");
  }
  {
    Scan scan (vinf);
    scan.disc.setPreferredVolume (5);	/* the list became shorter than the viewer's position */
    bool done = false;
    for (int guard = 0; guard < 50 && !done; guard++)
      {
	done = scan.step (192, true, false);
      }
    check (done, "the scan ends although the preferred volume is gone");
  }

  if (gFailures > 0)
    {
      std::fprintf (stderr, "repro_prefetch_return: %d failure(s)\n", gFailures);
      return 1;
    }
  std::printf ("PASS read-ahead is returned at every way out (%ld stop points of %ld operations)\n", runs - 1, total);
  return 0;
}
