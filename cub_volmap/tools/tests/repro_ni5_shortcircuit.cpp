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

/* repro_ni5_shortcircuit.cpp - verifies every ON and OFF condition of the NI-5
 * global refresh() short-circuit in FileDiscovery. */

#include "core/Options.hpp"
#include "ondisk/CubridHeaders.hpp"
#include "storage/FileDiscovery.hpp"
#include "storage/FileRegistry.hpp"
#include "storage/VolumeRepository.hpp"

#include <atomic>
#include <chrono>
#include <thread>
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <vector>

using namespace cub_volmap;

namespace
{
  constexpr int kPgSz = 16384;
  int gFailures = 0;

  void checkCond (bool ok, int line, const char *msg)
  {
    if (!ok)
      {
	std::fprintf (stderr, "FAIL line %d: %s\n", line, msg);
	gFailures++;
      }
  }
#define CHECK_NI5(c, m) checkCond ((c), __LINE__, (m))

  void writeAll (const std::string &path, const void *data, size_t len)
  {
    const int fd = open (path.c_str (), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0)
      {
	std::perror (path.c_str ());
	std::exit (2);
      }
    const char *p = static_cast<const char *> (data);
    size_t off = 0;
    while (off < len)
      {
	const ssize_t n = write (fd, p + off, len - off);
	if (n <= 0)
	  {
	    std::perror ("write");
	    close (fd);
	    std::exit (2);
	  }
	off += static_cast<size_t> (n);
      }
    close (fd);
  }

  void writeVinf (const std::string &path, const std::vector<std::pair<int, std::string>> &entries)
  {
    std::string body;
    for (const auto &e : entries)
      {
	body += std::to_string (e.first) + " " + e.second + "\n";
      }
    writeAll (path, body.data (), body.size ());
  }

  void writeVol (const std::string &path, int volid, int purpose, int nsect, unsigned char stabByte0 = 0x01)
  {
    const int prv = userAreaOffset ();
    const size_t total = static_cast<size_t> (nsect) * kSectNPages * kPgSz;
    std::vector<unsigned char> buf (total, 0);
    auto *vh = reinterpret_cast<DISK_VOLUME_HEADER *> (buf.data () + prv);
    std::memcpy (vh->magic, CUBRID_MAGIC_DATABASE_VOLUME, std::strlen (CUBRID_MAGIC_DATABASE_VOLUME));
    vh->iopagesize = static_cast<INT16> (kPgSz);
    vh->volid = static_cast<VOLID> (volid);
    vh->purpose = static_cast<DISK_VOLPURPOSE> (purpose);
    vh->sect_npgs = static_cast<INT16> (kSectNPages);
    vh->nsect_total = static_cast<DKNSECTS> (nsect);
    vh->stab_npages = 1;
    vh->stab_first_page = 1;
    vh->sys_lastpage = 1;
    vh->next_volid = NULL_VOLID;
    vh->db_creation = 1;
    auto *pr1 = reinterpret_cast<FILEIO_PAGE_RESERVED *> (buf.data () + kPgSz);
    pr1->pageid = 1;
    pr1->volid = static_cast<VOLID> (volid);
    pr1->ptype = PAGE_VOLBITMAP;
    buf[static_cast<size_t> (kPgSz) + static_cast<size_t> (prv)] = stabByte0;
    writeAll (path, buf.data (), buf.size ());
  }

  void writeLgatSample (const std::string &path, int64_t pageid, int16_t offset, const char *rel = "11.5.0")
  {
    std::vector<unsigned char> buf (512, 0);
    std::memcpy (buf.data (), "CUBRID/LogActive", 16);
    const size_t i = 32; // >= 25 and leaves plenty of room for +80 bytes
    std::memcpy (buf.data () + i, rel, std::strlen (rel) + 1);
    const INT16 iop = kPgSz;
    const INT16 logp = kPgSz;
    std::memcpy (buf.data () + i + 20, &iop, sizeof (iop));
    std::memcpy (buf.data () + i + 22, &logp, sizeof (logp));
    buf[i + 24] = 0; // shutdownState
    const uint64_t mvccNext = static_cast<uint64_t> (pageid * 10 + offset);
    std::memcpy (buf.data () + i + 32, &mvccNext, sizeof (mvccNext));
    LOG_LSA lsa{};
    lsa.pageid = pageid;
    lsa.offset = offset;
    std::memcpy (buf.data () + i + 64, &lsa, sizeof (lsa));
    std::memcpy (buf.data () + i + 72, &lsa, sizeof (lsa));
    writeAll (path, buf.data (), buf.size ());
  }

  void setMtime (const std::string &path, time_t sec, long nsec)
  {
    struct timespec ts[2];
    ts[0].tv_sec = sec;
    ts[0].tv_nsec = nsec;
    ts[1].tv_sec = sec;
    ts[1].tv_nsec = nsec;
    if (utimensat (AT_FDCWD, path.c_str (), ts, 0) != 0)
      {
	std::perror ("utimensat");
	std::exit (2);
      }
  }

  void ageMtime (const std::string &path, long ageSec = 5, long nsec = 123456789L)
  {
    struct timespec now{};
    clock_gettime (CLOCK_REALTIME, &now);
    setMtime (path, now.tv_sec - ageSec, nsec);
  }

  void flipStabByte0 (const std::string &path, unsigned char newByte, bool keepMtime)
  {
    struct stat st{};
    if (stat (path.c_str (), &st) != 0)
      {
	std::perror ("stat");
	std::exit (2);
      }
    const int fd = open (path.c_str (), O_RDWR);
    if (fd < 0)
      {
	std::perror ("open rw");
	std::exit (2);
      }
    const off_t off = static_cast<off_t> (kPgSz) + userAreaOffset ();
    if (pwrite (fd, &newByte, 1, off) != 1)
      {
	std::perror ("pwrite");
	close (fd);
	std::exit (2);
      }
    close (fd);
    if (keepMtime)
      {
	struct timespec ts[2] = {st.st_atim, st.st_mtim};
	if (utimensat (AT_FDCWD, path.c_str (), ts, 0) != 0)
	  {
	    std::perror ("utimensat freeze");
	    std::exit (2);
	  }
      }
  }

  void writeFileOnVol (const std::string &path, int nsect, unsigned char stabByte0 = 0x03)
  {
    writeVol (path, 0, static_cast<int> (DB_PERMANENT_DATA_PURPOSE), nsect, stabByte0);
    const int prv = userAreaOffset ();
    std::vector<char> page (kPgSz, 0);
    auto *pr = reinterpret_cast<FILEIO_PAGE_RESERVED *> (page.data ());
    pr->pageid = 64;
    pr->volid = 0;
    pr->ptype = PAGE_FTAB;
    pr->lsa.pageid = 10;
    pr->lsa.offset = 32;

    auto *fh = reinterpret_cast<FILE_HEADER *> (page.data () + prv);
    std::memset (fh, 0, sizeof (*fh));
    fh->type = FILE_HEAP;
    fh->self = {64, 0};
    fh->time_creation = 1;
    fh->vpid_sticky_first = {-1, -1};
    fh->n_sector_total = 1;
    fh->n_page_total = 4;
    fh->offset_to_partial_ftab = sizeof (FILE_HEADER);
    fh->offset_to_full_ftab = -1;
    fh->offset_to_user_page_ftab = -1;

    auto *ext = reinterpret_cast<FILE_EXTENSIBLE_DATA *> (page.data () + prv + sizeof (FILE_HEADER));
    ext->max_size = 1;
    ext->size_of_item = static_cast<INT16> (sizeof (FILE_PARTIAL_SECTOR));
    ext->n_items = 1;
    ext->vpid_next = {-1, -1};
    const int alignedHdr = static_cast<int> (DB_ALIGN (sizeof (FILE_EXTENSIBLE_DATA), MAX_ALIGNMENT));
    auto *items = reinterpret_cast<FILE_PARTIAL_SECTOR *> (reinterpret_cast<char *> (ext) + alignedHdr);
    items[0].vsid = {1, 0};
    items[0].page_bitmap = 0x0FULL;

    const int fd = open (path.c_str (), O_RDWR);
    if (fd < 0)
      {
	std::perror ("open");
	std::exit (2);
      }
    if (pwrite (fd, page.data (), page.size (), static_cast<off_t> (64) * kPgSz) != kPgSz)
      {
	std::perror ("pwrite fh");
	close (fd);
	std::exit (2);
      }
    close (fd);
  }
} // namespace

/* Print "ok" only when the block added no failure. */
static void okBlock (const char *msg)
{
  static int seen = 0;
  if (gFailures == seen)
    {
      std::printf ("  ok   %s\n", msg);
    }
  seen = gFailures;
}

/* Case 11: when armed, stall once right after the sector table of volume gStallIno was read. */
static std::atomic<bool> gStallArmed{false};
static std::atomic<int> gStallSeen{-1};
static std::atomic<ino_t> gStallIno{0};

static ssize_t
hookedPread (int fd, void *buf, size_t len, off_t off)
{
  const ssize_t n = syscall (SYS_pread64, fd, buf, len, off);
  const off_t stabByte = static_cast<off_t> (kPgSz) + userAreaOffset ();
  struct stat st;
  if (gStallArmed && n > 0 && off <= stabByte && stabByte < off + n && fstat (fd, &st) == 0
      && st.st_ino == gStallIno && gStallArmed.exchange (false))
    {
      gStallSeen = static_cast<unsigned char *> (buf)[stabByte - off];
      std::this_thread::sleep_for (std::chrono::milliseconds (120));
    }
  return n;
}

extern "C" ssize_t
pread (int fd, void *buf, size_t len, off_t off)
{
  return hookedPread (fd, buf, len, off);
}

extern "C" ssize_t
pread64 (int fd, void *buf, size_t len, off_t off)
{
  return hookedPread (fd, buf, len, off);
}

int main ()
{
  char dirTpl[] = "/tmp/volmap_repro_ni5_XXXXXX";
  char *basePtr = mkdtemp (dirTpl);
  if (basePtr == nullptr)
    {
      std::perror ("mkdtemp");
      return 2;
    }
  const std::string base = basePtr;
  struct Cleanup
  {
    std::string dir;
    ~Cleanup ()
    {
      (void) std::system (("rm -rf '" + dir + "'").c_str ());
    }
  } cleanup{base};

  const std::string v0 = base + "/db";
  const std::string v1 = base + "/db_x001";
  const std::string lg = base + "/db_lgat";
  const std::string vinf = base + "/db_vinf";

  auto openClean = [&] (const std::string &vi, VolumeRepository &vols, FileDiscovery &disc, bool fullSweep = false) {
    Options opts;
    opts.dbArg = vi;
    opts.noTracker = true;
    opts.fullSweep = fullSweep;
    CHECK_NI5 (vols.resolveAndOpen (opts), "resolveAndOpen");
    CHECK_NI5 (disc.discoverAll (), "discoverAll");
    CHECK_NI5 (disc.refresh () && !disc.lastRefreshShortCircuited (), "first refresh after open is a full pass");
  };

  writeLgatSample (lg, 1, 100);
  ActiveLogLsaSnapshot chkSnap;
  CHECK_NI5 (DatabaseConfig::readActiveLogLsa (lg, chkSnap), "synthetic _lgat parses via readActiveLogLsa");

  /* 1. ON condition: aged mtime, clean perm vols, unchanged _lgat -> short-circuit stays ON. */
  {
    writeFileOnVol (v0, 4, 0x03);
    writeVol (v1, 1, static_cast<int> (DB_PERMANENT_DATA_PURPOSE), 4, 0x01);
    writeVinf (vinf, {{0, v0}, {1, v1}, {-2, lg}});
    ageMtime (v0, 5, 123456789L);
    ageMtime (v1, 5, 123456789L);
    VolumeRepository vols;
    FileRegistry files;
    FileDiscovery disc (vols, files, true, false);
    openClean (vinf, vols, disc);
    Volume *pv1 = vols.findByVolId (1);
    CHECK_NI5 (pv1 != nullptr, "ON: vol1 exists");
    flipStabByte0 (v1, 0x03, true);
    CHECK_NI5 (disc.refresh (), "ON: refresh ok");
    CHECK_NI5 (disc.lastRefreshShortCircuited (), "ON: lastRefreshShortCircuited() == true");
    CHECK_NI5 (pv1->read ().stab[1] == 0, "ON: short-circuit skipped stab re-read when aged & unchanged");
    CHECK_NI5 (disc.lastRefreshWalked () == 0 && disc.lastRefreshCached () >= 1 && !disc.lastRefreshTrackerWalked (),
	       "ON: rfWalked=0 rfCached>=1 rfTrackerWalked=0");
    okBlock ("ON: aged clean perm vols + unchanged _lgat -> short-circuit HIT");
  }

  /* 2. OFF-1: syncVolumeList() and abortScan() clear snapshot -> next refresh must re-read. */
  {
    writeFileOnVol (v0, 4, 0x03);
    writeVol (v1, 1, static_cast<int> (DB_PERMANENT_DATA_PURPOSE), 4, 0x01);
    writeVinf (vinf, {{0, v0}, {1, v1}, {-2, lg}});
    ageMtime (v0, 5);
    ageMtime (v1, 5);
    VolumeRepository vols;
    FileRegistry files;
    FileDiscovery disc (vols, files, true, false);
    openClean (vinf, vols, disc);
    disc.syncVolumeList ();
    flipStabByte0 (v1, 0x03, true);
    CHECK_NI5 (disc.refresh (), "OFF-1a: refresh after syncVolumeList");
    CHECK_NI5 (!disc.lastRefreshShortCircuited (), "OFF-1a: short-circuit OFF");
    CHECK_NI5 (vols.findByVolId (1)->read ().stab[1] == 1, "OFF-1a: syncVolumeList cleared short-circuit");
    flipStabByte0 (v1, 0x01, true);
    disc.abortScan ();
    CHECK_NI5 (disc.refresh (), "OFF-1b: refresh after abortScan");
    CHECK_NI5 (!disc.lastRefreshShortCircuited (), "OFF-1b: short-circuit OFF");
    CHECK_NI5 (vols.findByVolId (1)->read ().stab[1] == 0, "OFF-1b: abortScan cleared short-circuit");
    okBlock ("OFF-1: syncVolumeList() and abortScan() disable short-circuit");
  }

  /* 3. OFF-2 (Case F): open-time skipped volume -> short-circuit MUST be OFF right after discoverAll/finishScan. */
  {
    const std::string bad = base + "/db_x003";
    std::vector<unsigned char> junk (kPgSz, 0x55);
    writeAll (bad, junk.data (), junk.size ());
    writeFileOnVol (v0, 4, 0x03);
    writeVol (v1, 1, static_cast<int> (DB_PERMANENT_DATA_PURPOSE), 4, 0x01);
    writeVinf (vinf, {{0, v0}, {1, v1}, {3, bad}, {-2, lg}});
    ageMtime (v0, 5);
    ageMtime (v1, 5);
    VolumeRepository vols;
    FileRegistry files;
    FileDiscovery disc (vols, files, true, false);
    openClean (vinf, vols, disc);
    CHECK_NI5 (!vols.skipped ().empty (), "OFF-2: open-time skipped volume recorded");
    flipStabByte0 (v1, 0x03, true);
    CHECK_NI5 (disc.refresh (), "OFF-2: refresh after discoverAll with open-time skip");
    CHECK_NI5 (!disc.lastRefreshShortCircuited (), "OFF-2: short-circuit OFF");
    CHECK_NI5 (vols.findByVolId (1)->read ().stab[1] == 1, "OFF-2 (Case F): discoverAll kept short-circuit OFF");
    flipStabByte0 (v1, 0x01, true);
    disc.finishScan ();
    CHECK_NI5 (disc.refresh (), "OFF-2b: refresh after finishScan with open-time skip");
    CHECK_NI5 (!disc.lastRefreshShortCircuited (), "OFF-2b: short-circuit OFF");
    CHECK_NI5 (vols.findByVolId (1)->read ().stab[1] == 0, "OFF-2b (Case F): finishScan kept short-circuit OFF");
    unlink (bad.c_str ());
    okBlock ("OFF-2 (Case F): open-time skipped volume keeps short-circuit OFF");
  }

  /* 4. OFF-3: runtime refresh skip / I/O error -> stays OFF until recovered, then re-enables ON. */
  {
    writeFileOnVol (v0, 4, 0x03);
    writeVol (v1, 1, static_cast<int> (DB_PERMANENT_DATA_PURPOSE), 4, 0x01);
    writeVinf (vinf, {{0, v0}, {1, v1}, {-2, lg}});
    ageMtime (v0, 5);
    ageMtime (v1, 5);
    VolumeRepository vols;
    FileRegistry files;
    FileDiscovery disc (vols, files, true, false);
    openClean (vinf, vols, disc);
    const int fd = open (v1.c_str (), O_RDWR | O_TRUNC);
    CHECK_NI5 (fd >= 0 && ftruncate (fd, kPgSz) == 0, "OFF-3: truncate v1");
    close (fd);
    bool ioErr = false;
    CHECK_NI5 (disc.refresh (&ioErr) && ioErr, "OFF-3: truncated vol triggers ioErr");
    ioErr = false;
    CHECK_NI5 (disc.refresh (&ioErr) && ioErr, "OFF-3: prevHadSkipped keeps short-circuit OFF");
    writeVol (v1, 1, static_cast<int> (DB_PERMANENT_DATA_PURPOSE), 4, 0x01);
    ageMtime (v1, 5);
    ioErr = false;
    CHECK_NI5 (disc.refresh (&ioErr) && !ioErr, "OFF-3: recovered vol clears ioErr");
    flipStabByte0 (v1, 0x03, true);
    CHECK_NI5 (disc.refresh (), "OFF-3: post-recovery refresh");
    CHECK_NI5 (disc.lastRefreshShortCircuited (), "OFF-3: short-circuit re-enabled");
    CHECK_NI5 (vols.findByVolId (1)->read ().stab[1] == 0, "OFF-3: short-circuit re-enabled after clean recovery");
    okBlock ("OFF-3: runtime skip keeps OFF, clean recovery re-enables ON");
  }

  /* 5. OFF-4: temp-purpose volume present -> stays OFF even with frozen aged mtime. */
  {
    const std::string tv = base + "/db_t32766";
    writeFileOnVol (v0, 4, 0x03);
    writeVol (v1, 1, static_cast<int> (DB_PERMANENT_DATA_PURPOSE), 4, 0x01);
    writeVol (tv, 32766, static_cast<int> (DB_TEMPORARY_DATA_PURPOSE), 2, 0x01);
    writeVinf (vinf, {{0, v0}, {1, v1}, {32766, tv}, {-2, lg}});
    ageMtime (v0, 5);
    ageMtime (v1, 5);
    ageMtime (tv, 5);
    VolumeRepository vols;
    FileRegistry files;
    FileDiscovery disc (vols, files, true, false);
    openClean (vinf, vols, disc);
    flipStabByte0 (v1, 0x03, true);
    CHECK_NI5 (disc.refresh (), "OFF-4: refresh with temp vol");
    CHECK_NI5 (!disc.lastRefreshShortCircuited (), "OFF-4: short-circuit OFF");
    CHECK_NI5 (vols.findByVolId (1)->read ().stab[1] == 1, "OFF-4: temp purpose disables short-circuit");
    unlink (tv.c_str ());
    okBlock ("OFF-4: temp-purpose volume disables short-circuit");
  }

  /* 6. OFF-5: _lgat missing or LSA changed -> stays OFF. */
  {
    unlink (lg.c_str ());
    writeFileOnVol (v0, 4, 0x03);
    writeVol (v1, 1, static_cast<int> (DB_PERMANENT_DATA_PURPOSE), 4, 0x01);
    writeVinf (vinf, {{0, v0}, {1, v1}});
    ageMtime (v0, 5);
    ageMtime (v1, 5);
    VolumeRepository vols;
    FileRegistry files;
    FileDiscovery disc (vols, files, true, false);
    openClean (vinf, vols, disc);
    flipStabByte0 (v1, 0x03, true);
    CHECK_NI5 (disc.refresh (), "OFF-5a: refresh without _lgat");
    CHECK_NI5 (!disc.lastRefreshShortCircuited (), "OFF-5a: short-circuit OFF");
    CHECK_NI5 (vols.findByVolId (1)->read ().stab[1] == 1, "OFF-5a: missing _lgat disables short-circuit");

    writeLgatSample (lg, 2, 100);
    writeVinf (vinf, {{0, v0}, {1, v1}, {-2, lg}});
    VolumeRepository vols2;
    FileRegistry files2;
    FileDiscovery disc2 (vols2, files2, true, false);
    openClean (vinf, vols2, disc2);
    /* First confirm short-circuit IS ON before changing _lgat. */
    CHECK_NI5 (disc2.refresh () && disc2.lastRefreshShortCircuited (), "OFF-5b pre: short-circuit ON when unchanged");
    writeLgatSample (lg, 2, 200);
    flipStabByte0 (v1, 0x03, true);
    CHECK_NI5 (disc2.refresh (), "OFF-5b: refresh with changed _lgat LSA");
    CHECK_NI5 (!disc2.lastRefreshShortCircuited (), "OFF-5b: short-circuit OFF after _lgat LSA change");
    CHECK_NI5 (vols2.findByVolId (1)->read ().stab[1] == 1, "OFF-5b: _lgat LSA change breaks short-circuit");
    okBlock ("OFF-5: missing or changed _lgat disables short-circuit");
  }

  /* 7. OFF-6: volume extended (nSectTotal / size) or aged mtime bumped -> breaks short-circuit. */
  {
    writeLgatSample (lg, 3, 100);
    writeFileOnVol (v0, 4, 0x03);
    writeVol (v1, 1, static_cast<int> (DB_PERMANENT_DATA_PURPOSE), 4, 0x01);
    writeVinf (vinf, {{0, v0}, {1, v1}, {-2, lg}});
    ageMtime (v0, 5);
    ageMtime (v1, 5);
    VolumeRepository vols;
    FileRegistry files;
    FileDiscovery disc (vols, files, true, false);
    openClean (vinf, vols, disc);
    CHECK_NI5 (disc.refresh () && disc.lastRefreshShortCircuited (), "OFF-6 pre: short-circuit ON when unchanged");
    flipStabByte0 (v1, 0x03, false);
    ageMtime (v1, 3, 222222222L);
    CHECK_NI5 (disc.refresh (), "OFF-6a: refresh after aged mtime bump");
    CHECK_NI5 (!disc.lastRefreshShortCircuited (), "OFF-6a: short-circuit OFF after aged mtime bump");
    CHECK_NI5 (vols.findByVolId (1)->read ().stab[1] == 1, "OFF-6a: aged mtime change breaks short-circuit");

    struct stat st{};
    CHECK_NI5 (stat (v1.c_str (), &st) == 0, "stat v1");
    writeVol (v1, 1, static_cast<int> (DB_PERMANENT_DATA_PURPOSE), 5, 0x01);
    setMtime (v1, st.st_mtim.tv_sec, st.st_mtim.tv_nsec);
    CHECK_NI5 (disc.refresh (), "OFF-6b: refresh after vol extend");
    CHECK_NI5 (!disc.lastRefreshShortCircuited (), "OFF-6b: short-circuit OFF after size change");
    CHECK_NI5 (vols.findByVolId (1)->read ().stab[1] == 0, "OFF-6b: size change breaks short-circuit");
    okBlock ("OFF-6: aged mtime bump and size change break short-circuit");
  }

  /* 8. OFF-7 (racy mtime): sub-sec <50ms, whole-sec <1s, and future mtime -> MUST stay OFF! */
  {
    writeLgatSample (lg, 4, 100);
    writeFileOnVol (v0, 4, 0x03);
    writeVol (v1, 1, static_cast<int> (DB_PERMANENT_DATA_PURPOSE), 4, 0x01);
    writeVinf (vinf, {{0, v0}, {1, v1}, {-2, lg}});
    ageMtime (v0, 5);

    struct timespec now{};
    clock_gettime (CLOCK_REALTIME, &now);
    setMtime (v1, now.tv_sec, now.tv_nsec);
    VolumeRepository vols;
    FileRegistry files;
    FileDiscovery disc (vols, files, true, false);
    openClean (vinf, vols, disc);
    flipStabByte0 (v1, 0x03, true);
    CHECK_NI5 (disc.refresh (), "OFF-7a: refresh with sub-sec racy mtime");
    CHECK_NI5 (!disc.lastRefreshShortCircuited (), "OFF-7a: short-circuit OFF");
    std::printf ("  diag OFF-7a: stab[1]=%d sc=%d walked=%ld cached=%ld\n", vols.findByVolId (1)->read ().stab[1],
		 disc.lastRefreshShortCircuited () ? 1 : 0, disc.lastRefreshWalked (), disc.lastRefreshCached ());
    CHECK_NI5 (vols.findByVolId (1)->read ().stab[1] == 1,
	       "OFF-7a: sub-second mtime within 50ms keeps short-circuit OFF");

    clock_gettime (CLOCK_REALTIME, &now);
    setMtime (v1, now.tv_sec, 0);
    CHECK_NI5 (disc.refresh (), "OFF-7b: refresh capturing whole-sec racy mtime");
    flipStabByte0 (v1, 0x01, true);
    CHECK_NI5 (disc.refresh (), "OFF-7b: refresh with whole-sec racy mtime");
    CHECK_NI5 (!disc.lastRefreshShortCircuited (), "OFF-7b: short-circuit OFF");
    std::printf ("  diag OFF-7b: stab[1]=%d sc=%d walked=%ld cached=%ld\n", vols.findByVolId (1)->read ().stab[1],
		 disc.lastRefreshShortCircuited () ? 1 : 0, disc.lastRefreshWalked (), disc.lastRefreshCached ());
    CHECK_NI5 (vols.findByVolId (1)->read ().stab[1] == 0,
	       "OFF-7b: whole-second mtime within 1s keeps short-circuit OFF");

    clock_gettime (CLOCK_REALTIME, &now);
    setMtime (v1, now.tv_sec + 10, 500000000L);
    CHECK_NI5 (disc.refresh (), "OFF-7c: refresh capturing future mtime");
    flipStabByte0 (v1, 0x03, true);
    CHECK_NI5 (disc.refresh (), "OFF-7c: refresh with future mtime");
    CHECK_NI5 (!disc.lastRefreshShortCircuited (), "OFF-7c: short-circuit OFF");
    std::printf ("  diag OFF-7c: stab[1]=%d sc=%d walked=%ld cached=%ld\n", vols.findByVolId (1)->read ().stab[1],
		 disc.lastRefreshShortCircuited () ? 1 : 0, disc.lastRefreshWalked (), disc.lastRefreshCached ());
    CHECK_NI5 (vols.findByVolId (1)->read ().stab[1] == 1,
	       "OFF-7c: future mtime keeps short-circuit OFF");

    ageMtime (v1, 3, 0);
    CHECK_NI5 (disc.refresh (), "OFF-7d: refresh capturing aged whole-sec mtime");
    flipStabByte0 (v1, 0x01, true);
    CHECK_NI5 (disc.refresh (), "OFF-7d: refresh with aged whole-sec mtime");
    std::printf ("  diag OFF-7d: stab[1]=%d sc=%d walked=%ld cached=%ld\n", vols.findByVolId (1)->read ().stab[1],
		 disc.lastRefreshShortCircuited () ? 1 : 0, disc.lastRefreshWalked (), disc.lastRefreshCached ());
    CHECK_NI5 (disc.lastRefreshShortCircuited () && vols.findByVolId (1)->read ().stab[1] == 1,
	       "OFF-7d: once whole-sec mtime ages past 1s, short-circuit turns ON");
    okBlock ("OFF-7: racy mtime (sub-sec <50ms, whole-sec <1s, future) keeps OFF; aged turns ON");
  }

  /* 9. OFF-8: out-of-range / untrusted stab volume -> stays OFF. */
  {
    const std::string v9 = base + "/db9";
    const std::string vinf9 = base + "/db9_vinf";
    const std::string lg9 = base + "/db9_lgat";
    std::vector<unsigned char> buf (2 * 64 * kPgSz, 0);
    std::memcpy (buf.data () + 16, CUBRID_MAGIC_DATABASE_VOLUME, std::strlen (CUBRID_MAGIC_DATABASE_VOLUME));
    writeAll (v9, buf.data (), buf.size ());
    writeLgatSample (lg9, 5, 100, "9.3.0");
    writeVinf (vinf9, {{0, v9}, {-2, lg9}});
    ageMtime (v9, 5);
    VolumeRepository vols;
    FileRegistry files;
    FileDiscovery disc (vols, files, true, false);
    openClean (vinf9, vols, disc);
    if (vols.count () == 1)
      {
	CHECK_NI5 (vols.at (0).stabOutOfRange (), "OFF-8: 9.x vol has stabOutOfRange");
	bool ioErr = false;
	CHECK_NI5 (disc.refresh (&ioErr), "OFF-8: refresh ok");
	CHECK_NI5 (!disc.lastRefreshShortCircuited (), "OFF-8: stabOutOfRange volume kept short-circuit OFF");
      }
    else
      {
	CHECK_NI5 (false, "OFF-8: expected 1 opened 9.x volume");
      }
    okBlock ("OFF-8: stabOutOfRange volume keeps short-circuit OFF");
  }

  /* 10. A write between open and the end of the scan must show up in the next refresh, even
   *     though its mtime is already older than the racy guard by then. */
  for (int progressive = 0; progressive < 2; progressive++)
    {
      writeLgatSample (lg, 6, 100);
      writeFileOnVol (v0, 4, 0x03);
      writeVol (v1, 1, static_cast<int> (DB_PERMANENT_DATA_PURPOSE), 4, 0x01);
      writeVinf (vinf, {{0, v0}, {1, v1}, {-2, lg}});
      ageMtime (v0, 5);
      ageMtime (v1, 5);
      VolumeRepository vols;
      FileRegistry files;
      FileDiscovery disc (vols, files, true, false);
      Options opts;
      opts.dbArg = vinf;
      opts.noTracker = true;
      CHECK_NI5 (vols.resolveAndOpen (opts), "STALE: resolveAndOpen");
      if (progressive)
	{
	  disc.beginProgressive ();
	}
      flipStabByte0 (v1, 0x03, false);
      ageMtime (v1, 2, 111111111L);
      if (progressive)
	{
	  for (int guard = 0; guard < 1000 && !disc.stepProgressive (1 << 20, true, false); guard++)
	    {
	    }
	}
      else
	{
	  CHECK_NI5 (disc.discoverAll (), "STALE: discoverAll");
	}
      CHECK_NI5 (disc.refresh (), "STALE: refresh");
      CHECK_NI5 (vols.findByVolId (1)->read ().stab[1] == 1,
		 progressive ? "STALE: write during the progressive scan seen by the next refresh"
			     : "STALE: write between open and discoverAll seen by the next refresh");
      okBlock (progressive ? "STALE-a: write during the progressive scan is not lost"
			   : "STALE-b: write between open and discoverAll is not lost");
    }

  /* 11. A writer runs while refresh() repeats. Once it stops, one more refresh must agree with the
   *     disk. The pread() hook stalls the last refresh right after it read vol1's sector table, so
   *     the last write is missed by that read and is older than the racy guard when it ends. */
  {
    writeLgatSample (lg, 7, 100);
    writeFileOnVol (v0, 4, 0x03);
    writeVol (v1, 1, static_cast<int> (DB_PERMANENT_DATA_PURPOSE), 4, 0x01);
    writeVinf (vinf, {{0, v0}, {1, v1}, {-2, lg}});
    ageMtime (v0, 5);
    VolumeRepository vols;
    FileRegistry files;
    FileDiscovery disc (vols, files, true, false);
    openClean (vinf, vols, disc);
    struct stat st1;
    CHECK_NI5 (stat (v1.c_str (), &st1) == 0, "WRITER: stat vol1");
    gStallIno = st1.st_ino;
    long stalled = 0, stale = 0;
    for (int round = 0; round < 6; round++)
      {
	unsigned char last = 0;
	std::atomic<bool> writing{false};
	gStallSeen = -1;
	std::thread writer ([&] () {
	  /* Write every 2 ms until the stall, then 5 more and end on a value that read did not see. */
	  for (int k = round, left = 5; left > 0 || last == gStallSeen; k++)
	    {
	      left -= gStallSeen >= 0 ? 1 : 0;
	      last = (k & 1) != 0 ? 0x01 : 0x03;
	      flipStabByte0 (v1, last, false);
	      writing = true;
	      std::this_thread::sleep_for (std::chrono::milliseconds (2));
	    }
	});
	while (!writing)
	  {
	    std::this_thread::yield ();
	  }
	for (int k = 0; k < 3; k++)
	  {
	    gStallArmed = k == 2;
	    CHECK_NI5 (disc.refresh (), "WRITER: refresh while writing");
	  }
	gStallArmed = false;
	stalled += gStallSeen >= 0 ? 1 : 0;
	if (gStallSeen < 0)
	  {
	    gStallSeen = 0;	/* let the writer finish; the check below reports it */
	  }
	writer.join ();
	CHECK_NI5 (disc.refresh (), "WRITER: refresh after the writer stopped");
	stale += vols.findByVolId (1)->read ().stab[1] != ((last & 0x02) != 0 ? 1 : 0);
      }
    std::printf ("  diag WRITER: 6 rounds, %ld with a write inside the refresh, %ld stale\n", stalled, stale);
    CHECK_NI5 (stalled == 6, "WRITER: every last refresh must be stalled for this case to mean anything");
    CHECK_NI5 (stale == 0, "WRITER: state equals the disk once the writer has stopped");
    okBlock ("WRITER: refresh converges to the disk after concurrent writes");
  }

  if (gFailures > 0)
    {
      std::fprintf (stderr, "repro_ni5_shortcircuit: %d FAILURE(S)\n", gFailures);
      return 1;
    }
  std::printf ("  ok   repro_ni5_shortcircuit: all ON/OFF conditions verified\n");
  return 0;
}
