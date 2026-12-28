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

/* repro_late_pages.cpp - a refresh must pick up a sector table page or a chained file table page
 * that reaches the disk after the file header page (the header LSA does not change again). */

#include "core/Options.hpp"
#include "ondisk/CubridHeaders.hpp"
#include "storage/FileDiscovery.hpp"
#include "storage/FileRegistry.hpp"
#include "storage/VolumeRepository.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

using namespace cub_volmap;

namespace
{
  constexpr int kPgSz = 16384;
  constexpr int kNSect = 8;
  int gFailures = 0;
  int gSeen = 0;

  void checkCond (bool ok, int line, const char *msg)
  {
    if (!ok)
      {
	std::fprintf (stderr, "FAIL line %d: %s\n", line, msg);
	gFailures++;
      }
  }
#define CHECK(c, m) checkCond ((c), __LINE__, (m))

  void okBlock (const char *msg)
  {
    std::printf ("  %s %s\n", gFailures == gSeen ? "ok  " : "FAIL", msg);
    gSeen = gFailures;
  }

  /* Write bytes and leave the file's mtime where it was. */
  void put (const std::string &path, const void *data, size_t len, off_t off)
  {
    struct stat st{};
    const int fd = open (path.c_str (), O_RDWR | O_CREAT, 0644);
    if (fd < 0 || fstat (fd, &st) != 0 || pwrite (fd, data, len, off) != static_cast<ssize_t> (len))
      {
	std::perror (path.c_str ());
	std::exit (2);
      }
    const struct timespec ts[2] = {st.st_atim, st.st_mtim};
    (void) futimens (fd, ts);
    close (fd);
  }

  void setStab (const std::string &path, unsigned char bits)
  {
    put (path, &bits, 1, static_cast<off_t> (kPgSz) + userAreaOffset ());
  }

  void writeVol (const std::string &path, unsigned char bits)
  {
    const int prv = userAreaOffset ();
    std::vector<unsigned char> buf (static_cast<size_t> (kNSect) * kSectNPages * kPgSz, 0);
    auto *vh = reinterpret_cast<DISK_VOLUME_HEADER *> (buf.data () + prv);
    std::memcpy (vh->magic, CUBRID_MAGIC_DATABASE_VOLUME, std::strlen (CUBRID_MAGIC_DATABASE_VOLUME));
    vh->iopagesize = static_cast<INT16> (kPgSz);
    vh->volid = 0;
    vh->purpose = DB_PERMANENT_DATA_PURPOSE;
    vh->sect_npgs = static_cast<INT16> (kSectNPages);
    vh->nsect_total = kNSect;
    vh->stab_npages = 1;
    vh->stab_first_page = 1;
    vh->sys_lastpage = 1;
    vh->next_volid = NULL_VOLID;
    vh->db_creation = 1;
    auto *pr1 = reinterpret_cast<FILEIO_PAGE_RESERVED *> (buf.data () + kPgSz);
    pr1->pageid = 1;
    pr1->ptype = PAGE_VOLBITMAP;
    buf[static_cast<size_t> (kPgSz + prv)] = bits;
    put (path, buf.data (), buf.size (), 0);
  }

  void ageMtime (const std::string &path)
  {
    struct timespec now{};
    clock_gettime (CLOCK_REALTIME, &now);
    const struct timespec ts[2] = {{now.tv_sec - 5, 1234}, {now.tv_sec - 5, 1234}};
    (void) utimensat (AT_FDCWD, path.c_str (), ts, 0);
  }

  void writeLgat (const std::string &path)
  {
    std::vector<unsigned char> buf (512, 0);
    std::memcpy (buf.data (), "CUBRID/LogActive", 16);
    std::memcpy (buf.data () + 32, "11.5.0", 7);
    const INT16 iop = kPgSz;
    std::memcpy (buf.data () + 52, &iop, sizeof (iop));
    std::memcpy (buf.data () + 54, &iop, sizeof (iop));
    LOG_LSA lsa{};
    lsa.pageid = 1;
    lsa.offset = 100;
    std::memcpy (buf.data () + 96, &lsa, sizeof (lsa));
    std::memcpy (buf.data () + 104, &lsa, sizeof (lsa));
    put (path, buf.data (), buf.size (), 0);
  }

  int fillTable (char *at, const std::vector<int> &sects, VPID next)
  {
    auto *ext = reinterpret_cast<FILE_EXTENSIBLE_DATA *> (at);
    ext->max_size = static_cast<INT16> (8 * sizeof (FILE_PARTIAL_SECTOR));
    ext->size_of_item = static_cast<INT16> (sizeof (FILE_PARTIAL_SECTOR));
    ext->n_items = static_cast<INT16> (sects.size ());
    ext->vpid_next = next;
    const int hdr = static_cast<int> (DB_ALIGN (sizeof (FILE_EXTENSIBLE_DATA), MAX_ALIGNMENT));
    for (size_t i = 0; i < sects.size (); i++)
      {
	FILE_PARTIAL_SECTOR ps{};
	ps.vsid = {sects[i], 0};
	ps.page_bitmap = 0x0FULL;
	std::memcpy (at + hdr + i * sizeof (ps), &ps, sizeof (ps));
      }
    return hdr;
  }

  void stamp (char *page, int pageid, int lsaPage)
  {
    auto *pr = reinterpret_cast<FILEIO_PAGE_RESERVED *> (page);
    pr->pageid = pageid;
    pr->volid = 0;
    pr->ptype = PAGE_FTAB;
    pr->lsa.pageid = lsaPage;
    pr->lsa.offset = 32;
  }

  /* A heap file whose header is the first page of sector `sect`. */
  void writeFile (const std::string &path, int sect, const std::vector<int> &sects, int lsaPage, VPID next = {-1, -1})
  {
    std::vector<char> page (kPgSz, 0);
    stamp (page.data (), sect * kSectNPages, lsaPage);
    auto *fh = reinterpret_cast<FILE_HEADER *> (page.data () + userAreaOffset ());
    fh->type = FILE_HEAP;
    fh->self = {sect * kSectNPages, 0};
    fh->time_creation = 1;
    fh->vpid_sticky_first = {-1, -1};
    fh->n_sector_total = 2;
    fh->n_page_total = 8;
    fh->offset_to_partial_ftab = sizeof (FILE_HEADER);
    fh->offset_to_full_ftab = -1;
    fh->offset_to_user_page_ftab = -1;
    (void) fillTable (page.data () + userAreaOffset () + sizeof (FILE_HEADER), sects, next);
    put (path, page.data (), page.size (), static_cast<off_t> (sect) * kSectNPages * kPgSz);
  }

  void writeTablePage (const std::string &path, int pageid, const std::vector<int> &sects, int lsaPage)
  {
    std::vector<char> page (kPgSz, 0);
    stamp (page.data (), pageid, lsaPage);
    (void) fillTable (page.data () + userAreaOffset (), sects, VPID{-1, -1});
    put (path, page.data (), page.size (), static_cast<off_t> (pageid) * kPgSz);
  }

  struct Viewer
  {
    VolumeRepository vols;
    FileRegistry files;
    FileDiscovery disc{vols, files, true, false};
    explicit Viewer (const std::string &vinf)
    {
      Options opts;
      opts.dbArg = vinf;
      opts.noTracker = true;
      CHECK (vols.resolveAndOpen (opts) && disc.discoverAll (), "open");
    }
    std::string ownerOf (int sect)
    {
      const int o = vols.at (0).read ().owner[static_cast<size_t> (sect)];
      return o < 0 ? "?" : std::to_string (files[o].vfid.fileid / kSectNPages);
    }
  };
} // namespace

int main ()
{
  char dirTpl[] = "/tmp/volmap_repro_late_XXXXXX";
  if (mkdtemp (dirTpl) == nullptr)
    {
      return 2;
    }
  const std::string base = dirTpl;
  struct Cleanup
  {
    std::string dir;
    ~Cleanup () { (void) std::system (("rm -rf '" + dir + "'").c_str ()); }
  } cleanup{base};
  const std::string vol = base + "/db", vinf = base + "/db_vinf", lgat = base + "/db_lgat";
  const std::string list = "0 " + vol + "\n-2 " + lgat + "\n";
  put (vinf, list.data (), list.size (), 0);
  writeLgat (lgat);

  /* 1. The header lists sectors 1 and 2; the sector table shows 2 free until later. */
  {
    writeVol (vol, 0x03);
    writeFile (vol, 1, {1, 2}, 10);
    ageMtime (vol);
    Viewer v (vinf);
    CHECK (v.disc.refresh () && v.ownerOf (1) == "1" && v.ownerOf (2) == "?", "sector 2 is not reserved yet");
    CHECK (v.disc.refresh () && !v.disc.lastRefreshShortCircuited (), "no short-circuit while a file list is incomplete");
    setStab (vol, 0x07);
    CHECK (v.disc.refresh (), "refresh");
    CHECK (!v.disc.lastRefreshShortCircuited () && v.disc.lastRefreshWalked () >= 1, "the file is read again");
    CHECK (v.ownerOf (2) == "1", "sector 2 belongs to file 1 once the sector table has it");
    CHECK (v.disc.refresh () && v.disc.lastRefreshShortCircuited (), "short-circuit is back once the list is complete");
    okBlock ("sector table page written after the file header (log and mtime unchanged)");
  }

  /* 2. The table continues on page 65, which reaches the disk after the header. */
  {
    writeVol (vol, 0x07);
    writeFile (vol, 1, {1}, 10, VPID{65, 0});
    writeTablePage (vol, 65, {}, 9);
    ageMtime (vol);
    Viewer v (vinf);
    CHECK (v.disc.refresh () && v.ownerOf (2) == "?", "sector 2 is not listed yet");
    writeTablePage (vol, 65, {2}, 10);
    struct timespec now{};
    clock_gettime (CLOCK_REALTIME, &now);
    const struct timespec ts[2] = {{now.tv_sec - 3, 0}, {now.tv_sec - 3, 0}};
    (void) utimensat (AT_FDCWD, vol.c_str (), ts, 0);
    CHECK (v.disc.refresh () && !v.disc.lastRefreshShortCircuited (), "a written volume is not short-circuited");
    CHECK (v.ownerOf (2) == "1", "sector 2 belongs to file 1 once the chained table page has it");
    const struct timespec t2[2] = {{now.tv_sec - 2, 0}, {now.tv_sec - 2, 0}};
    (void) utimensat (AT_FDCWD, vol.c_str (), t2, 0);
    CHECK (v.disc.refresh () && v.disc.lastRefreshWalked () == 0, "an unchanged chained table stays cached");
    okBlock ("chained file table page written after the file header");
  }

  /* 3. Files 1 and 3 both list sector 2; file 1 gives it up later. */
  {
    writeVol (vol, 0x0f);
    writeFile (vol, 1, {1, 2}, 10);
    writeFile (vol, 3, {3, 2}, 10);
    ageMtime (vol);
    Viewer v (vinf);
    CHECK (v.disc.refresh () && v.ownerOf (2) == "1", "the first file keeps the sector");
    writeFile (vol, 1, {1}, 11);
    for (int i = 0; i < 2; i++)
      {
	setStab (vol, 0x0f);
	const struct timespec ts[2] = {{1000 + i, 0}, {1000 + i, 0}};
	(void) utimensat (AT_FDCWD, vol.c_str (), ts, 0);
	CHECK (v.disc.refresh (), "refresh");
      }
    CHECK (v.ownerOf (2) == "3", "sector 2 goes to file 3");
    okBlock ("sector released by the other file later");
  }

  /* 4. Real damage: the sector never becomes reserved. Read again each time, reported once. */
  {
    writeVol (vol, 0x03);
    writeFile (vol, 1, {1, 2}, 10);
    ageMtime (vol);
    Viewer v (vinf);
    for (int i = 0; i < 3; i++)
      {
	CHECK (v.disc.refresh () && !v.disc.lastRefreshShortCircuited (), "damage keeps the full pass on");
	CHECK (v.disc.unreservedSectorsSnapshot ().size () == 1, "one claim, not one per refresh");
      }
    okBlock ("damage stays reported once per refresh");
  }

  if (gFailures > 0)
    {
      std::fprintf (stderr, "repro_late_pages: %d FAILURE(S)\n", gFailures);
      return 1;
    }
  return 0;
}
