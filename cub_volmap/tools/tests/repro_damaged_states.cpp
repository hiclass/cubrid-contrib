#include "scratch_dir.hpp"

#include "analysis/DiagnosticsEngine.hpp"
#include "core/Options.hpp"
#include "monitor/DiskIoMonitor.hpp"
#include "monitor/ProcessMonitor.hpp"
#include "ondisk/CubridHeaders.hpp"
#include "render/BatchReporter.hpp"
#include "storage/FileDiscovery.hpp"
#include "storage/FileRegistry.hpp"
#include "storage/RecordInspector.hpp"
#include "storage/VolumeRepository.hpp"

#include <csignal>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <functional>
#include <string>
#include <sys/stat.h>
#include <sys/wait.h>
#include <ctime>
#include <unistd.h>
#include <vector>

using namespace cub_volmap;

#define CHECK(cond)                                                                                       \
  do                                                                                                      \
    {                                                                                                     \
      if (!(cond))                                                                                        \
	{                                                                                                 \
	  std::fprintf (stderr, "REPRO_DAMAGED_STATES CHECK FAILED at line %d: %s\n", __LINE__, #cond);            \
	  std::exit (1);                                                                                  \
	}                                                                                                 \
    }                                                                                                     \
  while (0)

namespace
{
  constexpr int kPgSz = 16384;

  struct SectSpec
  {
    INT16 volid;
    DKNSECTS sectid;
    uint64_t bitmap;
  };

  struct TrackSpec
  {
    INT32 fileid;
    INT16 volid;
    INT16 type;
    unsigned char isMarkedDeleted;
    unsigned char pad[7];
  };
  static_assert (sizeof (TrackSpec) == 16, "TrackSpec size");

  void writeVol (const std::string &path, INT16 volid, DKNSECTS nsect, uint64_t stabMask, PAGEID bootFileId)
  {
    const int prv = userAreaOffset ();
    std::vector<char> page (kPgSz, 0);
    const int fd = ::open (path.c_str (), O_CREAT | O_TRUNC | O_RDWR, 0644);
    CHECK (fd >= 0);
    CHECK (::ftruncate (fd, static_cast<off_t> (nsect) * kSectNPages * kPgSz) == 0);

    auto *vhdr = reinterpret_cast<DISK_VOLUME_HEADER *> (page.data () + prv);
    std::memset (vhdr, 0, sizeof (*vhdr));
    std::memcpy (vhdr->magic, CUBRID_MAGIC_DATABASE_VOLUME, std::strlen (CUBRID_MAGIC_DATABASE_VOLUME));
    vhdr->iopagesize = kPgSz;
    vhdr->volid = volid;
    vhdr->purpose = DB_PERMANENT_DATA_PURPOSE;
    vhdr->sect_npgs = kSectNPages;
    vhdr->nsect_total = nsect;
    vhdr->stab_npages = 1;
    vhdr->stab_first_page = 1;
    vhdr->sys_lastpage = 1;
    vhdr->boot_hfid = {{bootFileId, volid}, bootFileId};
    CHECK (::pwrite (fd, page.data (), kPgSz, 0) == kPgSz);

    std::memset (page.data (), 0, kPgSz);
    auto *pr1 = reinterpret_cast<FILEIO_PAGE_RESERVED *> (page.data ());
    pr1->pageid = 1;
    pr1->volid = volid;
    pr1->ptype = PAGE_VOLBITMAP;
    std::memcpy (page.data () + prv, &stabMask, sizeof (stabMask));
    CHECK (::pwrite (fd, page.data (), kPgSz, kPgSz) == kPgSz);
    ::close (fd);
  }

  void writeFileHeader (const std::string &path, INT16 volid, PAGEID pageid, FILE_TYPE ftype,
			int64_t timeCreation, const std::vector<SectSpec> &sects, int64_t lsaPage,
			VPID stickyFirst = {-1, -1})
  {
    const int prv = userAreaOffset ();
    std::vector<char> page (kPgSz, 0);
    auto *pr = reinterpret_cast<FILEIO_PAGE_RESERVED *> (page.data ());
    pr->pageid = pageid;
    pr->volid = volid;
    pr->ptype = PAGE_FTAB;
    pr->lsa.pageid = lsaPage;
    pr->lsa.offset = 32;

    auto *fh = reinterpret_cast<FILE_HEADER *> (page.data () + prv);
    std::memset (fh, 0, sizeof (*fh));
    fh->type = ftype;
    fh->self = {pageid, volid};
    fh->time_creation = timeCreation;
    fh->vpid_sticky_first = stickyFirst;
    fh->n_sector_total = static_cast<int> (sects.size ());
    fh->n_page_total = 4 * static_cast<int> (sects.size ());
    fh->offset_to_partial_ftab = sizeof (FILE_HEADER);
    fh->offset_to_full_ftab = -1;
    fh->offset_to_user_page_ftab = -1;

    auto *ext = reinterpret_cast<FILE_EXTENSIBLE_DATA *> (page.data () + prv + sizeof (FILE_HEADER));
    ext->max_size = static_cast<int> (sects.size ());
    ext->size_of_item = static_cast<INT16> (sizeof (FILE_PARTIAL_SECTOR));
    ext->n_items = static_cast<int> (sects.size ());
    ext->vpid_next = {-1, -1};
    const int alignedHdr = static_cast<int> (DB_ALIGN (sizeof (FILE_EXTENSIBLE_DATA), MAX_ALIGNMENT));
    auto *items = reinterpret_cast<FILE_PARTIAL_SECTOR *> (reinterpret_cast<char *> (ext) + alignedHdr);
    for (size_t i = 0; i < sects.size (); i++)
      {
	items[i].vsid = {sects[i].sectid, sects[i].volid};
	items[i].page_bitmap = sects[i].bitmap;
      }

    const int fd = ::open (path.c_str (), O_RDWR);
    CHECK (fd >= 0);
    CHECK (::pwrite (fd, page.data (), kPgSz, static_cast<off_t> (pageid) * kPgSz) == kPgSz);
    ::close (fd);
  }

  void writeBootHeapPage (const std::string &path, INT16 volid, PAGEID pageid, VFID trackerVfid)
  {
    const int prv = userAreaOffset ();
    const int userSz = VolumeLayoutDetector::userAreaSize (VolumeLayout::V114Plus, kPgSz);
    std::vector<char> page (kPgSz, 0);
    auto *pr = reinterpret_cast<FILEIO_PAGE_RESERVED *> (page.data ());
    pr->pageid = pageid;
    pr->volid = volid;
    pr->ptype = PAGE_HEAP;
    auto *sph = reinterpret_cast<SPAGE_HEADER *> (page.data () + prv);
    sph->num_slots = 2;
    auto *slot1 = reinterpret_cast<SPAGE_SLOT *> (page.data () + prv + userSz - sizeof (SPAGE_SLOT)) - 1;
    slot1->record_type = REC_HOME;
    slot1->record_length = sizeof (VFID);
    slot1->offset_to_record = 128;
    std::memcpy (page.data () + prv + 128, &trackerVfid, sizeof (trackerVfid));
    const int fd = ::open (path.c_str (), O_RDWR);
    CHECK (fd >= 0);
    CHECK (::pwrite (fd, page.data (), kPgSz, static_cast<off_t> (pageid) * kPgSz) == kPgSz);
    ::close (fd);
  }

  void writeTrackerPage (const std::string &path, INT16 volid, PAGEID pageid,
			 const std::vector<TrackSpec> &items, int64_t lsaPage, int pflag, int overrideNItems)
  {
    const int prv = userAreaOffset ();
    std::vector<char> page (kPgSz, 0);
    auto *pr = reinterpret_cast<FILEIO_PAGE_RESERVED *> (page.data ());
    pr->pageid = pageid;
    pr->volid = volid;
    pr->ptype = PAGE_FTAB;
    pr->pflag = static_cast<unsigned short> (pflag);
    pr->lsa.pageid = lsaPage;
    pr->lsa.offset = 16;

    auto *ext = reinterpret_cast<FILE_EXTENSIBLE_DATA *> (page.data () + prv);
    ext->max_size = static_cast<int> (items.size ());
    ext->size_of_item = static_cast<INT16> (sizeof (TrackSpec));
    ext->n_items = static_cast<INT16> ((overrideNItems >= 0) ? overrideNItems : static_cast<int> (items.size ()));
    ext->vpid_next = {-1, -1};
    const int alignedHdr = static_cast<int> (DB_ALIGN (sizeof (FILE_EXTENSIBLE_DATA), MAX_ALIGNMENT));
    std::memcpy (page.data () + prv + alignedHdr, items.data (), items.size () * sizeof (TrackSpec));

    const int fd = ::open (path.c_str (), O_RDWR);
    CHECK (fd >= 0);
    CHECK (::pwrite (fd, page.data (), kPgSz, static_cast<off_t> (pageid) * kPgSz) == kPgSz);
    ::close (fd);
  }

  void writeVinf (const std::string &path, const std::string &v0)
  {
    FILE *fp = std::fopen (path.c_str (), "w");
    CHECK (fp != nullptr);
    std::fprintf (fp, "0 %s\n", v0.c_str ());
    std::fclose (fp);
  }


  void setFormat (const std::string &p, int fmt)
  {
    const int fd = ::open (p.c_str (), O_RDWR);
    std::vector<char> b (kPgSz);
    CHECK (::pread (fd, b.data (), kPgSz, 0) == kPgSz);
    reinterpret_cast<DISK_VOLUME_HEADER *> (b.data () + userAreaOffset ())->storage_format = fmt;
    { auto *vh = reinterpret_cast<DISK_VOLUME_HEADER *> (b.data () + userAreaOffset ()); vh->offset_to_vol_fullname = 0; vh->offset_to_next_vol_fullname = 1; vh->offset_to_vol_remarks = 2; vh->next_volid = -1; }
    { char *f = b.data () + userAreaOffset (); const INT64 t = 1750000000; std::memcpy (f + offsetof (DISK_VOLUME_HEADER, db_creation), &t, 8); std::memcpy (f + offsetof (DISK_VOLUME_HEADER, vol_creation), &t, 8); }
    CHECK (::pwrite (fd, b.data (), kPgSz, 0) == kPgSz);
    ::close (fd);
  }
  void oosPage (const std::string &p, PAGEID pageid, unsigned off, unsigned len, int fill)
  {
    const int prv = userAreaOffset ();
    const int us = VolumeLayoutDetector::userAreaSize (VolumeLayout::V114Plus, kPgSz);
    std::vector<char> b (kPgSz, 0);
    auto *pr = reinterpret_cast<FILEIO_PAGE_RESERVED *> (b.data ());
    pr->pageid = pageid; pr->volid = 0; pr->ptype = static_cast<unsigned char> (PAGE_OOS);
    std::memset (b.data () + prv + off, fill, us - off);
    auto *sph = reinterpret_cast<SPAGE_HEADER *> (b.data () + prv);
    sph->num_slots = 2;
    auto *sl = reinterpret_cast<SPAGE_SLOT *> (b.data () + prv + us - sizeof (SPAGE_SLOT)) - 1;
    sl->record_type = REC_HOME; sl->record_length = len; sl->offset_to_record = off;
    const int fd = ::open (p.c_str (), O_RDWR);
    CHECK (::pwrite (fd, b.data (), kPgSz, static_cast<off_t> (pageid) * kPgSz) == kPgSz);
    ::close (fd);
  }
  void base (const std::string &v0, uint64_t stab)
  {
    writeVol (v0, 0, 8, stab, 64);
    writeFileHeader (v0, 0, 64, FILE_HEAP, 100, {{0, 1, 3ULL}}, 10);
    writeBootHeapPage (v0, 0, 65, {128, 0});
    writeFileHeader (v0, 0, 128, FILE_TRACKER, 101, {{0, 2, 3ULL}}, 11, {129, 0});
  }

  void setUp (const std::string &v0, const std::string &vinf, Options &opts)
  {
    writeVinf (vinf, v0);
    opts.dbArg = vinf;
    base (v0, 0x0F);
  }

  void caseOosSlot (const std::string &dir)
  {
    const std::string v0 = dir + "/v0", vinf = dir + "/v_vinf";
    Options opts;
    setUp (v0, vinf, opts);
    writeFileHeader (v0, 0, 192, FILE_INTERNAL_LOB, 102, {{0, 3, 0xFULL}}, 12);
    writeTrackerPage (v0, 0, 129, {{64, 0, FILE_HEAP, 0, {0}}, {192, 0, static_cast<INT16> (FILE_INTERNAL_LOB), 0, {0}}},
		      50, 0, -1);
    setFormat (v0, 4);
    const int us = VolumeLayoutDetector::userAreaSize (VolumeLayout::V114Plus, kPgSz);
    VolumeRepository vols;
    FileRegistry files;
    FileDiscovery disc (vols, files, false, false);
    CHECK (vols.resolveAndOpen (opts) && disc.discoverAll ());
    RecordInspector ri (vols, files);
    oosPage (v0, 194, 200, 10, 0x41);	/* shorter than its header */
    CHECK (ri.describeSlot (vols.at (0), 194, 1).find ("OOS record corrupt?") != std::string::npos);
    /* The header ends at the page end; the page trailer after it looks like a LOB unit header. */
    oosPage (v0, 194, us - static_cast<int> (sizeof (OOS_RECORD_HEADER)), 16000, 0);
    const unsigned char unit[8] = {0, 0, 0, 5, 0, 0, 0, 5};
    const int fd = ::open (v0.c_str (), O_RDWR);
    CHECK (::pwrite (fd, unit, sizeof (unit), static_cast<off_t> (194) * kPgSz + userAreaOffset () + us) == 8);
    ::close (fd);
    CHECK (ri.describeSlot (vols.at (0), 194, 1).find ("LOB chunk #0") != std::string::npos);
    CHECK (ri.describeSlotShort (vols.at (0), 194, 1).find ("LOB chunk #0") != std::string::npos);
    std::printf ("PASS damaged OOS slot is described, page trailer is not read as a LOB unit\n");
  }

  void caseUnknownFormat (const std::string &dir)
  {
    const std::string v0 = dir + "/f0", vinf = dir + "/f_vinf";
    for (int fmt = 4; fmt <= 5; fmt++)
      {
	Options opts;
	setUp (v0, vinf, opts);
	writeFileHeader (v0, 0, 192, FILE_HEAP, 102, {{0, 3, 0xFULL}}, 12);
	writeFileHeader (v0, 0, 196, FILE_HEAP, 103, {{0, 3, 0xFULL}}, 13);
	writeTrackerPage (v0, 0, 129, {{64, 0, FILE_HEAP, 0, {0}}, {192, 0, FILE_HEAP, 0, {0}}, {196, 0, FILE_HEAP, 0, {0}}},
			  50, 0, -1);
	setFormat (v0, fmt);
	VolumeRepository vols;
	FileRegistry files;
	FileDiscovery disc (vols, files, false, false);
	CHECK (vols.resolveAndOpen (opts) && disc.discoverAll ());
	long n = 0;
	INT16 dv = -1;
	DKNSECTS ds = -1;
	disc.dupSectorSnapshot (n, dv, ds);
	CHECK (n == 1);
	const auto unres = disc.unreservedSectorsSnapshot ();
	RecordInspector ri (vols, files);
	const DiagnosticReport rep = DiagnosticsEngine::evaluate (opts, vols, files, BufferPoolSnapshot (), ri, 0, n, dv, ds,
								  &unres);
	CHECK (rep.findings.size () == (fmt == 4 ? 2U : 0U));
      }
    std::printf ("PASS duplicate_sector_owner and stale_file_entry only on a known storage format\n");
  }

  void setNextVolume (const std::string &file, const std::string &next, const std::string &storedName = "")
  {
    const std::string &p = storedName.empty () ? file : storedName;
    const int fd = ::open (file.c_str (), O_RDWR);
    std::vector<char> b (kPgSz);
    CHECK (::pread (fd, b.data (), kPgSz, 0) == kPgSz);
    auto *vh = reinterpret_cast<DISK_VOLUME_HEADER *> (b.data () + userAreaOffset ());
    vh->next_volid = next.empty () ? NULL_VOLID : 1;
    vh->offset_to_vol_fullname = 0;
    vh->offset_to_next_vol_fullname = static_cast<INT16> (p.size () + 1);
    vh->offset_to_vol_remarks = static_cast<INT16> (p.size () + next.size () + 2);
    char *var = reinterpret_cast<char *> (vh) + offsetof (DISK_VOLUME_HEADER, var_fields);
    std::memcpy (var, p.c_str (), p.size () + 1);
    std::memcpy (var + p.size () + 1, next.c_str (), next.size () + 1);
    var[p.size () + next.size () + 2] = 0;
    CHECK (::pwrite (fd, b.data (), kPgSz, 0) == kPgSz);
    ::close (fd);
  }

  /* -V 0 limits what is shown, not which permanent volumes a rescan opens. */
  void caseAddedVolume (const std::string &dir, bool byVinf)
  {
    const std::string db = dir + (byVinf ? "/a" : "/c"), v1 = db + "_x001", vinf = db + "_vinf";
    Options opts;
    base (db, 0x07);
    writeTrackerPage (db, 0, 129, {{64, 0, FILE_HEAP, 0, {0}}}, 50, 0, -1);
    setNextVolume (db, "");
    writeVinf (vinf, db);
    opts.dbArg = byVinf ? vinf : db;
    opts.volFilter.enable ();
    opts.volFilter.select (0);
    VolumeRepository vols;
    FileRegistry files;
    FileDiscovery disc (vols, files, false, false);
    CHECK (vols.resolveAndOpen (opts) && disc.discoverAll ());
    CHECK (vols.count () == 1);

    writeVol (v1, 1, 8, 0x03, 64);
    setNextVolume (v1, "");
    setNextVolume (db, v1);
    writeFileHeader (db, 0, 64, FILE_HEAP, 100, {{0, 1, 3ULL}, {1, 1, 0xFULL}}, 20);
    FILE *fp = std::fopen (vinf.c_str (), "a");
    std::fprintf (fp, "1 %s\n", v1.c_str ());
    std::fclose (fp);
    bool inodeChanged = false;
    CHECK (vols.rescanLiveVolumes (opts.volFilter, true, inodeChanged) && !inodeChanged);
    CHECK (vols.count () == 2);
    CHECK (disc.refresh ());
    const Volume *nv = vols.findByVolId (1);
    CHECK (nv != nullptr && nv->read ().owner[1] >= 0);
    std::printf ("PASS a volume added while -V 0 is given is opened (%s)\n", byVinf ? "vinf" : "volume chain");
  }

  void writeLgat (const std::string &path, int64_t pageid, const char *release = "11.5.0")
  {
    std::vector<char> b (512, 0);
    std::memcpy (b.data (), "CUBRID/LogActive", 16);
    std::memcpy (b.data () + 32, release, std::strlen (release) + 1);
    const INT16 psz = kPgSz;
    std::memcpy (b.data () + 52, &psz, sizeof (psz));
    std::memcpy (b.data () + 54, &psz, sizeof (psz));
    LOG_LSA lsa{};
    lsa.pageid = pageid;
    lsa.offset = 100;
    std::memcpy (b.data () + 96, &lsa, sizeof (lsa));
    std::memcpy (b.data () + 104, &lsa, sizeof (lsa));
    const int fd = ::open (path.c_str (), O_CREAT | O_TRUNC | O_WRONLY, 0644);
    CHECK (::write (fd, b.data (), b.size ()) == static_cast<ssize_t> (b.size ()));
    ::close (fd);
  }

  void setMtime (const std::string &p, time_t sec)
  {
    const struct timespec ts[2] = {{sec, 123456789L}, {sec, 123456789L}};
    CHECK (::utimensat (AT_FDCWD, p.c_str (), ts, 0) == 0);
  }

  /* A tracker that could not be read once is read again, even when nothing was written since. */
  void caseTrackerReadFails (const std::string &dir)
  {
    const std::string v0 = dir + "/t0", vinf = dir + "/t_vinf", lgat = dir + "/t_lgat";
    const time_t t0 = std::time (nullptr) - 60;
    Options opts;
    setUp (v0, vinf, opts);
    FILE *fp = std::fopen (vinf.c_str (), "a");
    std::fprintf (fp, "-2 %s\n", lgat.c_str ());
    std::fclose (fp);
    writeLgat (lgat, 1);
    writeTrackerPage (v0, 0, 129, {{64, 0, FILE_HEAP, 0, {0}}}, 50, 0, -1);
    setFormat (v0, 4);
    setMtime (v0, t0);
    VolumeRepository vols;
    FileRegistry files;
    FileDiscovery disc (vols, files, false, false);
    CHECK (vols.resolveAndOpen (opts) && disc.discoverAll () && disc.trackerState () == 1);
    CHECK (disc.refresh () && disc.refresh () && disc.lastRefreshShortCircuited ());

    const std::vector<TrackSpec> both = {{64, 0, FILE_HEAP, 0, {0}}, {192, 0, FILE_HEAP, 0, {0}}};
    writeFileHeader (v0, 0, 192, FILE_HEAP, 102, {{0, 3, 0xFULL}}, 12);
    writeTrackerPage (v0, 0, 129, both, 60, 1, -1);	/* cannot be interpreted this time */
    writeLgat (lgat, 2);
    setMtime (v0, t0 + 10);
    CHECK (disc.refresh () && !disc.lastRefreshShortCircuited ());
    writeTrackerPage (v0, 0, 129, both, 60, 0, -1);
    setMtime (v0, t0 + 10);
    CHECK (disc.refresh () && !disc.lastRefreshShortCircuited ());
    const int fi = files.find (0, 192);
    CHECK (fi >= 0 && files[fi].tracked != 0);
    CHECK (disc.refresh () && disc.lastRefreshShortCircuited ());
    std::printf ("PASS a failed tracker read is repeated by the next refresh\n");
  }

  /* The index an overflow key file belongs to can change while every other header field stays. */
  void caseOverflowKeyOwner (const std::string &dir)
  {
    const std::string v0 = dir + "/k0", vinf = dir + "/k_vinf";
    Options opts;
    setUp (v0, vinf, opts);
    const auto put = [&v0] (INT32 root, int64_t lsa)
    {
      writeFileHeader (v0, 0, 192, FILE_BTREE_OVERFLOW_KEY, 102, {{0, 3, 0xFULL}}, lsa);
      const BTID b = {{64, 0}, root};
      const int fd = ::open (v0.c_str (), O_RDWR);
      const off_t at = static_cast<off_t> (192) * kPgSz + userAreaOffset () + offsetof (FILE_HEADER, descriptor)
		       + offsetof (FILE_OVF_BTREE_DES, btid);
      CHECK (::pwrite (fd, &b, sizeof (b), at) == static_cast<ssize_t> (sizeof (b)));
      ::close (fd);
    };
    put (70, 12);
    writeTrackerPage (v0, 0, 129, {{64, 0, FILE_HEAP, 0, {0}}, {192, 0, static_cast<INT16> (FILE_BTREE_OVERFLOW_KEY), 0, {0}}},
		      50, 0, -1);
    setFormat (v0, 4);
    VolumeRepository vols;
    FileRegistry files;
    FileDiscovery disc (vols, files, false, false);
    CHECK (vols.resolveAndOpen (opts) && disc.discoverAll ());
    const int fi = files.find (0, 192);
    CHECK (fi >= 0 && files[fi].indexBtid.root_pageid == 70);
    put (71, 13);
    CHECK (disc.refresh ());
    CHECK (files[fi].indexBtid.root_pageid == 71);
    std::printf ("PASS an overflow key file follows its index\n");
  }

  std::vector<std::string> batchLines (const Options &opts)
  {
    VolumeRepository vols;
    FileRegistry files;
    FileDiscovery disc (vols, files, false, false);
    CHECK (vols.resolveAndOpen (opts) && disc.discoverAll ());
    RecordInspector ri (vols, files);
    ProcessMonitor proc;
    DiskIoMonitor io;
    const BufferPoolSnapshot bufmap;
    BatchReporter rep (opts, vols, files, disc, bufmap, proc, io, ri);
    FILE *fp = std::tmpfile ();
    CHECK (fp != nullptr);
    (void) rep.emit (fp);
    std::rewind (fp);
    std::vector<std::string> out;
    char line[4096];
    while (std::fgets (line, sizeof (line), fp) != nullptr)
      {
	out.emplace_back (line);
      }
    std::fclose (fp);
    return out;
  }

  /* Index of the first line from FROM with every word in WORDS, or -1. */
  int lineWith (const std::vector<std::string> &out, const std::vector<std::string> &words, size_t from = 0)
  {
    for (size_t i = from; i < out.size (); i++)
      {
	bool all = true;
	for (const std::string &w : words)
	  {
	    all = all && out[i].find (w) != std::string::npos;
	  }
	if (all)
	  {
	    return static_cast<int> (i);
	  }
      }
    return -1;
  }

  /* 1024 sectors in 64 cells; every cell has 15 reserved sectors and an unreserved one. */
  void caseScatteredUnreserved (const std::string &dir)
  {
    const std::string v0 = dir + "/s0", vinf = dir + "/s_vinf";
    Options opts;
    writeVinf (vinf, v0);
    opts.dbArg = vinf;
    opts.width = 64;
    opts.rows = 1;
    opts.color = false;
    writeVol (v0, 0, 1024, ~0ULL, 64);
    setFormat (v0, 4);
    std::vector<unsigned char> stab (128, 0xFF);
    for (size_t i = 1; i < stab.size (); i += 2)
      {
	stab[i] = 0x7F;
      }
    const int fd = ::open (v0.c_str (), O_RDWR);
    CHECK (::pwrite (fd, stab.data (), stab.size (), kPgSz + userAreaOffset ()) == 128);
    ::close (fd);
    const std::vector<std::string> out = batchLines (opts);
    const int bottom = lineWith (out, {"╰", " 960.0", " 64.0 "});
    const int row = lineWith (out, {"│ unresv", " 64.0  │"});
    CHECK (bottom > 0);
    CHECK (row > 0 && row < bottom);
    std::printf ("PASS unreserved space that shares every cell has its figure\n");
  }

  /* Volume 1 of an unknown release has no usable sector table and an unknown purpose. */
  void caseUntrustedTable (const std::string &dir)
  {
    const std::string v0 = dir + "/u0", v1 = dir + "/u0_x001", vinf = dir + "/u_vinf", lgat = dir + "/u_lgat";
    Options opts;
    setUp (v0, vinf, opts);
    writeTrackerPage (v0, 0, 129, {{64, 0, FILE_HEAP, 0, {0}}}, 50, 0, -1);
    writeFileHeader (v0, 0, 64, FILE_HEAP, 100, {{0, 1, 3ULL}, {1, 2, 0xFULL}}, 10);
    setFormat (v0, 4);
    writeVol (v1, 1, 8, 0xFF, 64);
    setFormat (v1, 4);
    const int fd = ::open (v1.c_str (), O_RDWR);
    const INT32 purpose = 99;
    const INT16 none = 0;
    CHECK (::pwrite (fd, &purpose, 4, userAreaOffset () + offsetof (DISK_VOLUME_HEADER, purpose)) == 4);
    CHECK (::pwrite (fd, &none, 2, userAreaOffset () + offsetof (DISK_VOLUME_HEADER, stab_npages)) == 2);
    ::close (fd);
    writeLgat (lgat, 1, "12.0.0");
    FILE *fp = std::fopen (vinf.c_str (), "a");
    std::fprintf (fp, "1 %s\n-2 %s\n", v1.c_str (), lgat.c_str ());
    std::fclose (fp);
    opts.width = 64;
    opts.color = false;
    const std::vector<std::string> out = batchLines (opts);
    const int top = lineWith (out, {"╭", "unknown 1: "});
    CHECK (top > 0);
    const size_t from = static_cast<size_t> (top);
    CHECK (lineWith (out, {"left out of the total"}, from) > 0);
    CHECK (lineWith (out, {"│ meta", "#"}, from) < 0);
    CHECK (lineWith (out, {"│ data ", " ? "}, from) > 0 && lineWith (out, {"│ unknown", " ? "}, from) > 0);
    const int row = lineWith (out, {" unknown 1 ", "?", " 8.0"}, from);
    CHECK (row > 0 && out[static_cast<size_t> (row)].find ('%') == std::string::npos);
    CHECK (out[static_cast<size_t> (row) + 1].find ('%') == std::string::npos);
    const int total = lineWith (out, {" total "}, static_cast<size_t> (row));
    CHECK (total > 0 && out[static_cast<size_t> (total)].find ("(50%)") != std::string::npos);
    CHECK (out[static_cast<size_t> (total)].find (" 8.0") != std::string::npos);
    /* On its own there is nothing to add up, so no row of zeros. */
    opts.volFilter.enable ();
    opts.volFilter.select (1);
    const std::vector<std::string> alone = batchLines (opts);
    const int only = lineWith (alone, {" unknown 1 ", "?", " 8.0"});
    CHECK (only > 0 && lineWith (alone, {" total "}, static_cast<size_t> (only)) < 0);
    std::printf ("PASS a volume without a usable sector table is left out of the totals\n");
  }

  /* The child is a copy of this program until it execs itself under the server's name. */
  void caseExec (const std::string &dir)
  {
    const std::string held = dir + "/held";
    const int fd = ::open (held.c_str (), O_CREAT | O_RDWR, 0644);
    struct stat st{};
    CHECK (fd >= 0 && ::fstat (fd, &st) == 0);
    int go[2];
    CHECK (::pipe (go) == 0);
    const pid_t p = ::fork ();
    CHECK (p >= 0);	/* kill (-1) below would reach every process */
    if (p == 0)
      {
	char c;
	(void) !::read (go[0], &c, 1);
	::execl ("/proc/self/exe", "cub_server", "execdb", static_cast<char *> (nullptr));
	::_exit (9);
      }
    const std::vector<FileId> vf = {FileId{st.st_dev, st.st_ino}};
    ProcessMonitor m;
    m.scan ("execdb", "11.5.0", "", vf);
    CHECK (m.snapshot ().serverPid == 0);
    CHECK (::write (go[1], "x", 1) == 1);
    for (int i = 0; i < 100 && m.snapshot ().serverPid != p; i++)
      {
	::usleep (20000);
	m.scan ("execdb", "11.5.0", "", vf);
      }
    const bool seen = (m.snapshot ().serverPid == p);
    ::kill (p, SIGKILL);
    (void) ::waitpid (p, nullptr, 0);
    ::close (fd);
    CHECK (seen);
    std::printf ("PASS a process that becomes cub_server by exec is found\n");
  }

  int withKind (const std::vector<DiagnosticItem> &items, const char *kind)
  {
    int n = 0;
    for (const auto &it : items)
      {
	n += (it.kind == kind) ? 1 : 0;
      }
    return n;
  }

  DiagnosticReport judge (const Options &opts, VolumeRepository &vols, FileRegistry &files, FileDiscovery &disc)
  {
    long n = 0;
    INT16 dv = -1;
    DKNSECTS ds = -1;
    disc.dupSectorSnapshot (n, dv, ds);
    const auto unres = disc.unreservedSectorsSnapshot ();
    RecordInspector ri (vols, files);
    return DiagnosticsEngine::evaluate (opts, vols, files, BufferPoolSnapshot (), ri, 0, n, dv, ds, &unres);
  }

  void patchHeader (const std::string &p, const std::function<void (DISK_VOLUME_HEADER *)> &fn)
  {
    const int fd = ::open (p.c_str (), O_RDWR);
    std::vector<char> b (kPgSz);
    CHECK (::pread (fd, b.data (), kPgSz, 0) == kPgSz);
    fn (reinterpret_cast<DISK_VOLUME_HEADER *> (b.data () + userAreaOffset ()));
    CHECK (::pwrite (fd, b.data (), kPgSz, 0) == kPgSz);
    ::close (fd);
  }

  void setStab (const std::string &p, uint64_t mask)
  {
    const int fd = ::open (p.c_str (), O_RDWR);
    CHECK (::pwrite (fd, &mask, sizeof (mask), kPgSz + userAreaOffset ()) == 8);
    ::close (fd);
  }

  void put32 (char *p, int v)
  {
    const uint32_t b = __builtin_bswap32 (static_cast<uint32_t> (v));
    std::memcpy (p, &b, 4);
  }

  void put16 (char *p, int v)
  {
    const uint16_t b = __builtin_bswap16 (static_cast<uint16_t> (v));
    std::memcpy (p, &b, 2);
  }

  void putOid (char *p, int pageid, int slotid, int volid)
  {
    put32 (p, pageid);
    put16 (p + 4, slotid);
    put16 (p + 6, volid);
  }

  /* A slotted page of volume 0 whose records are slots 1, 2, ... */
  void slottedPage (const std::string &p, PAGEID pageid, PAGE_TYPE ptype, const std::vector<std::string> &recs)
  {
    const int prv = userAreaOffset ();
    const int us = VolumeLayoutDetector::userAreaSize (VolumeLayout::V114Plus, kPgSz);
    std::vector<char> b (kPgSz, 0);
    auto *pr = reinterpret_cast<FILEIO_PAGE_RESERVED *> (b.data ());
    pr->pageid = pageid;
    pr->ptype = static_cast<unsigned char> (ptype);
    reinterpret_cast<SPAGE_HEADER *> (b.data () + prv)->num_slots = static_cast<INT16> (recs.size () + 1);
    auto *sl = reinterpret_cast<SPAGE_SLOT *> (b.data () + prv + us - sizeof (SPAGE_SLOT));
    unsigned off = 128;
    for (size_t i = 0; i < recs.size (); i++)
      {
	auto *s = sl - (i + 1);
	s->record_type = REC_HOME;
	s->record_length = static_cast<unsigned> (recs[i].size ());
	s->offset_to_record = off;
	std::memcpy (b.data () + prv + off, recs[i].data (), recs[i].size ());
	off += static_cast<unsigned> (DB_ALIGN (recs[i].size (), 8));
      }
    const int fd = ::open (p.c_str (), O_RDWR);
    CHECK (::pwrite (fd, b.data (), kPgSz, static_cast<off_t> (pageid) * kPgSz) == kPgSz);
    ::close (fd);
  }

  std::string classInfo (int objs32, int64_t objs64)
  {
    std::string r (56, '\0');
    put32 (&r[12], 77);
    put32 (&r[16], objs32);
    const uint64_t b = __builtin_bswap64 (static_cast<uint64_t> (objs64));
    std::memcpy (&r[32], &b, 8);
    return r;
  }

  void caseCatalogRecords (const std::string &dir)
  {
    const std::string v0 = dir + "/g0", vinf = dir + "/g_vinf";
    Options opts;
    setUp (v0, vinf, opts);
    writeFileHeader (v0, 0, 64, FILE_HEAP, 100, {{0, 1, 7ULL}}, 10);
    const OID classOid = {66, 1, 0};
    int fd = ::open (v0.c_str (), O_RDWR);
    CHECK (::pwrite (fd, &classOid, sizeof (classOid),
		     static_cast<off_t> (64) * kPgSz + userAreaOffset () + offsetof (FILE_HEADER, descriptor)
			 + offsetof (FILE_HEAP_DES, class_oid)) == static_cast<ssize_t> (sizeof (classOid)));
    ::close (fd);
    /* class record: 8 byte header, 18 offsets of 4 bytes, rep_dir at 80 + 8, name at 200 */
    std::string cls (240, '\0');
    put32 (&cls[8], 192);
    putOid (&cls[88], 194, 1, 0);
    cls[200] = 5;
    cls.replace (201, 5, "t_cnt");
    slottedPage (v0, 66, PAGE_HEAP, {cls});
    writeFileHeader (v0, 0, 192, FILE_CATALOG, 102, {{0, 3, 0xFULL}}, 12);
    std::string repDir (32, '\0');
    put32 (&repDir[0], 194);
    put16 (&repDir[8], NULL_REPRID);
    put16 (&repDir[10], 2);
    put32 (&repDir[16], 194);
    put16 (&repDir[24], NULL_REPRID);
    put16 (&repDir[26], 3);
    /* disk representation with one attribute of the size used up to 11.3 */
    std::string repr (56 + 80, '\0');
    put32 (&repr[0], 9);
    putOid (&repr[56 + 20], 66, 1, 0);
    slottedPage (v0, 194, PAGE_CATALOG, {repDir, classInfo (0, 5000000000LL), classInfo (777, 0), repr});
    writeTrackerPage (v0, 0, 129, {{64, 0, FILE_HEAP, 0, {0}}, {192, 0, FILE_CATALOG, 0, {0}}}, 50, 0, -1);
    setFormat (v0, 4);
    VolumeRepository vols;
    FileRegistry files;
    FileDiscovery disc (vols, files, false, false);
    CHECK (vols.resolveAndOpen (opts) && disc.discoverAll ());
    RecordInspector ri (vols, files);
    CHECK (ri.describeSlot (vols.at (0), 194, 1).find ("repr directory of t_cnt") != std::string::npos);
    CHECK (ri.describeSlot (vols.at (0), 194, 2).find ("objects 5000000000") != std::string::npos);
    CHECK (ri.describeSlot (vols.at (0), 194, 3).find ("objects 777") != std::string::npos);
    CHECK (ri.describeSlot (vols.at (0), 194, 4).find ("disk representation #9 of t_cnt") != std::string::npos);
    std::printf ("PASS catalog records: 64-bit and 32-bit object counts, 80 byte attribute\n");
  }

  /* Overflow files of a user table, a system table and the heap of class definitions (no class OID). */
  void caseSystemOverflow (const std::string &dir)
  {
    const std::string v0 = dir + "/so0", vinf = dir + "/so_vinf";
    Options opts;
    setUp (v0, vinf, opts);
    opts.width = 64;
    setStab (v0, 0x7F);
    const OID owner[3] = {{66, 1, 0}, {66, 2, 0}, {NULL_PAGEID, NULL_SLOTID, NULL_VOLID}};
    std::vector<std::string> recs;
    for (int i = 0; i < 2; i++)
      {
	/* class record: 8 byte header, 18 offsets of 4 bytes, flags at 80 + 64 */
	std::string cls (240, '\0');
	put32 (&cls[8], 192);
	put32 (&cls[144], i == 0 ? 2 : 3);
	recs.push_back (cls);
      }
    slottedPage (v0, 66, PAGE_HEAP, recs);
    for (int i = 0; i < 3; i++)
      {
	const PAGEID hdr = 256 + 64 * i;
	writeFileHeader (v0, 0, hdr, FILE_MULTIPAGE_OBJECT_HEAP, 110 + i, {{0, 4 + i, 1ULL}}, 20 + i);
	const int fd = ::open (v0.c_str (), O_RDWR);
	CHECK (::pwrite (fd, &owner[i], sizeof (OID),
			 static_cast<off_t> (hdr) * kPgSz + userAreaOffset () + offsetof (FILE_HEADER, descriptor)
			     + offsetof (FILE_OVF_HEAP_DES, class_oid)) == static_cast<ssize_t> (sizeof (OID)));
	::close (fd);
      }
    for (int simple = 0; simple <= 1; simple++)
      {
	opts.simple = simple != 0;
	const std::vector<std::string> out = batchLines (opts);
	const int head = lineWith (out, {" MB ", "cat/sys", "size"});
	CHECK (head >= 0);
	int catsys = -1, data = -1, ovf = -1;
	/* tracker + two system overflow files, one heap, one user overflow file */
	CHECK (std::sscanf (out[static_cast<size_t> (head) + 1].c_str (), " files %d %d %d", &catsys, &data, &ovf) == 3);
	CHECK (catsys == 3 && data == 1 && ovf == 1);
	/* on the cat/sys line they keep the OOS/OVF colours, the tracker has the red of cat/sys */
	CHECK (simple != 0 || lineWith (out, {"cat/sys", "\033[31m⠤", "\033[38;5;172m⠤", "\033[38;5;215m⠤"}) > 0);
      }
    std::printf ("PASS overflow files of system tables are counted as cat/sys\n");
  }

  /* A file loses its only sector and a new file takes its place in the list during one refresh. */
  void caseReusedEntry (const std::string &dir)
  {
    const std::string v0 = dir + "/r0", vinf = dir + "/r_vinf";
    Options opts;
    setUp (v0, vinf, opts);
    setStab (v0, 0x37);
    writeFileHeader (v0, 0, 320, FILE_HEAP, 102, {{0, 4, 1ULL}}, 12);
    VolumeRepository vols;
    FileRegistry files;
    FileDiscovery disc (vols, files, true, false);
    CHECK (vols.resolveAndOpen (opts) && disc.discoverAll ());
    const int old = files.find (0, 320);
    CHECK (old >= 0);
    setStab (v0, 0x2F);
    writeFileHeader (v0, 0, 192, FILE_HEAP, 103, {{0, 3, 1ULL}}, 60);
    CHECK (disc.refresh ());
    CHECK (files.find (0, 192) == old);
    CHECK (withKind (judge (opts, vols, files, disc).findings, "file_sector_not_reserved") == 0);
    std::printf ("PASS a claim of a removed file is not charged to the file that took its entry\n");
  }

  void caseMixedFormat (const std::string &dir)
  {
    const std::string v0 = dir + "/x0", v1 = dir + "/x1", vinf = dir + "/x_vinf";
    Options opts;
    setUp (v0, vinf, opts);
    writeVol (v1, 1, 8, 0x07, 64);
    writeFileHeader (v0, 0, 192, static_cast<FILE_TYPE> (FILE_LAST), 102, {{0, 3, 1ULL}, {1, 1, 1ULL}}, 12);
    setFormat (v0, 5);
    setFormat (v1, 4);
    FILE *fp = std::fopen (vinf.c_str (), "a");
    std::fprintf (fp, "1 %s\n", v1.c_str ());
    std::fclose (fp);
    for (int only1 = 0; only1 <= 1; only1++)
      {
	if (only1)
	  {
	    opts.volFilter.enable ();
	    opts.volFilter.select (1);
	  }
	VolumeRepository vols;
	FileRegistry files;
	FileDiscovery disc (vols, files, false, true);
	CHECK (vols.resolveAndOpen (opts) && disc.discoverAll ());
	const DiagnosticReport rep = judge (opts, vols, files, disc);
	CHECK (rep.findings.empty ());
	CHECK (withKind (rep.notes, "storage_format_unsupported") == 1);
      }
    std::printf ("PASS no ownership finding when another volume has an unknown storage format\n");
  }

  /* Volume 1 is fine, volume 0 is not and is left out with -V. */
  void caseHiddenUnknownFormat (const std::string &dir)
  {
    const std::string v0 = dir + "/h0", v1 = dir + "/h1", vinf = dir + "/h_vinf";
    Options opts;
    setUp (v0, vinf, opts);
    writeVol (v1, 1, 8, 0x07, 64);
    setFormat (v0, 5);
    setFormat (v1, 4);
    FILE *fp = std::fopen (vinf.c_str (), "a");
    std::fprintf (fp, "1 %s\n", v1.c_str ());
    std::fclose (fp);
    opts.width = 64;
    opts.check = true;
    opts.volFilter.enable ();
    opts.volFilter.select (1);
    const std::vector<std::string> out = batchLines (opts);
    CHECK (lineWith (out, {"no findings"}) >= 0);
    CHECK (lineWith (out, {"ownership fully attributed"}) < 0);
    std::printf ("PASS owner checks that were left out are not reported as passed\n");
  }

  /* The header page of a file was given to another use, but its old bytes are still there. */
  void caseHeaderPageType (const std::string &dir)
  {
    for (int tde = 0; tde <= 1; tde++)
      {
	const std::string v0 = dir + "/pt0", vinf = dir + "/pt_vinf";
	Options opts;
	setUp (v0, vinf, opts);
	writeFileHeader (v0, 0, 192, FILE_HEAP, 102, {{0, 3, 1ULL}}, 12);
	writeTrackerPage (v0, 0, 129, {{64, 0, FILE_HEAP, 0, {0}}, {192, 0, FILE_HEAP, 0, {0}}}, 50, 0, -1);
	VolumeRepository vols;
	FileRegistry files;
	FileDiscovery disc (vols, files, false, false);
	CHECK (vols.resolveAndOpen (opts) && disc.discoverAll () && disc.trackerState () == 1);
	CHECK (files.find (0, 192) >= 0);

	writeFileHeader (v0, 0, 192, FILE_HEAP, 102, {{0, 3, 1ULL}}, 70);
	const int fd = ::open (v0.c_str (), O_RDWR);
	FILEIO_PAGE_RESERVED pr;
	CHECK (::pread (fd, &pr, sizeof (pr), 192L * kPgSz) == static_cast<ssize_t> (sizeof (pr)));
	pr.ptype = static_cast<unsigned char> (tde ? PAGE_FTAB : PAGE_HEAP);
	pr.pflag = static_cast<unsigned char> (tde ? 1 : 0);
	CHECK (::pwrite (fd, &pr, sizeof (pr), 192L * kPgSz) == static_cast<ssize_t> (sizeof (pr)));
	::close (fd);
	CHECK (disc.refresh () && files.find (0, 192) < 0);

	VolumeRepository vols2;
	FileRegistry files2;
	FileDiscovery disc2 (vols2, files2, false, false);
	CHECK (vols2.resolveAndOpen (opts) && disc2.discoverAll () && files2.find (0, 192) < 0);
      }
    std::printf ("PASS a page that is no longer a file table page is not read as a file header\n");
  }

  /* The tracker is read again by a refresh whose result is thrown away. */
  void caseTrackerBackDiscarded (const std::string &dir)
  {
    const std::string v0 = dir + "/tb0", vinf = dir + "/tb_vinf";
    Options opts;
    setUp (v0, vinf, opts);
    writeTrackerPage (v0, 0, 129, {{64, 0, FILE_HEAP, 0, {0}}}, 50, 1, -1);
    VolumeRepository vols;
    FileRegistry files;
    FileDiscovery disc (vols, files, false, false);
    CHECK (vols.resolveAndOpen (opts) && disc.discoverAll () && disc.trackerState () == -1);
    writeTrackerPage (v0, 0, 129, {{64, 0, FILE_HEAP, 0, {0}}}, 51, 0, -1);
    bool created = false;
    CHECK (vols.at (0).prepareShadowBuffers (created) && files.prepareShadow () && disc.refresh ());
    CHECK (disc.trackerState () == -1);
    files.useReadAsWrite ();
    vols.at (0).useReadAsWrite ();
    disc.invalidateTrackerCache ();
    CHECK (disc.refresh () && disc.trackerState () == 1);
    std::printf ("PASS a tracker read again counts only when its refresh is shown\n");
  }

  /* This program under another name, from a child that first runs prep. */
  pid_t spawnAs (const std::vector<const char *> &argv, const std::function<void ()> &prep)
  {
    int up[2];
    CHECK (::pipe2 (up, O_CLOEXEC) == 0);
    const pid_t p = ::fork ();
    CHECK (p >= 0);
    if (p == 0)
      {
	prep ();
	std::vector<char *> av;
	for (const char *a : argv)
	  {
	    av.push_back (const_cast<char *> (a));
	  }
	av.push_back (nullptr);
	::execv ("/proc/self/exe", av.data ());
	::_exit (9);
      }
    ::close (up[1]);
    char c;
    CHECK (::read (up[0], &c, 1) == 0);	/* closed by the exec */
    ::close (up[0]);
    ::usleep (50000);
    return p;
  }

  void reap (pid_t p)
  {
    CHECK (p > 0);
    ::kill (p, SIGKILL);
    (void) ::waitpid (p, nullptr, 0);
  }

  /* A standalone utility cannot work on the files our server has open. */
  void caseUtilityBesideServer (const std::string &dir)
  {
    const std::string held = dir + "/ub_held";
    const int fd = ::open (held.c_str (), O_CREAT | O_RDWR, 0666);
    struct stat st{};
    CHECK (fd >= 0 && ::fstat (fd, &st) == 0);
    const std::vector<FileId> vf = {FileId{st.st_dev, st.st_ino}};
    const auto dropFile = [fd] () { ::close (fd); };
    {
      const pid_t srv = spawnAs ({"cub_server", "ubdb"}, [] () {});
      const pid_t utl = spawnAs ({"cub_admin", "checkdb", "-Sv", "ubdb"}, dropFile);
      ProcessMonitor m;
      m.scan ("ubdb", "11.5.0", "", vf);
      const bool ok = m.snapshot ().serverPid == srv && m.snapshot ().util.empty ();
      reap (utl);
      reap (srv);
      CHECK (ok);
    }
    if (::geteuid () == 0)
      {
	/* server and viewer of one account, the utility of another: its open files cannot be listed */
	const pid_t srv = spawnAs ({"cub_server", "ubdb"}, [] () { (void) !::setgid (65534); (void) !::setuid (65534); });
	const pid_t utl = spawnAs ({"cub_admin", "checkdb", "-S", "ubdb"}, dropFile);
	const pid_t viewer = ::fork ();
	CHECK (viewer >= 0);
	if (viewer == 0)
	  {
	    if (::setgid (65534) != 0 || ::setuid (65534) != 0)
	      {
		::_exit (3);
	      }
	    ProcessMonitor m;
	    m.scan ("ubdb", "11.5.0", "", vf);
	    ::_exit (m.snapshot ().serverPid != srv ? 2 : m.snapshot ().util.empty () ? 0 : 1);
	  }
	int ws = 0;
	(void) ::waitpid (viewer, &ws, 0);
	reap (utl);
	reap (srv);
	CHECK (WIFEXITED (ws) && WEXITSTATUS (ws) == 0);
      }
    ::close (fd);
    std::printf ("PASS a standalone utility beside our server is not taken for ours\n");
  }

  /* Something that is neither our server nor a known utility has the active log locked. */
  void caseUnknownLockHolder (const std::string &dir)
  {
    const std::string lg = dir + "/ul_lgat";
    const int fd = ::open (lg.c_str (), O_CREAT | O_RDWR, 0644);
    CHECK (fd >= 0);
    int ready[2];
    CHECK (::pipe (ready) == 0);
    const pid_t p = ::fork ();
    CHECK (p >= 0);
    if (p == 0)
      {
	struct flock fl{};
	fl.l_type = F_WRLCK;
	const bool ok = ::fcntl (fd, F_SETLK, &fl) == 0;
	(void) !::write (ready[1], ok ? "y" : "n", 1);
	::sleep (30);
	::_exit (0);
      }
    char c = 0;
    CHECK (::read (ready[0], &c, 1) == 1);
    ProcessMonitor m;
    m.scan ("uldb", "11.5.0", lg, {});
    const std::string state = m.serverStateName ();
    const pid_t holder = m.snapshot ().logLockPid;
    reap (p);
    CHECK (c == 'y' && holder == p);
    m.scan ("uldb", "11.5.0", lg, {});
    const std::string after = m.serverStateName ();
    ::close (fd);
    CHECK (state == "unknown" && after == "not_running");
    std::printf ("PASS a log locked by an unidentified process is not reported as not running\n");
  }

  void caseNegativeFormat (const std::string &dir)
  {
    const std::string v0 = dir + "/n0", vinf = dir + "/n_vinf";
    Options opts;
    setUp (v0, vinf, opts);
    setFormat (v0, -1);
    VolumeRepository vols;
    FileRegistry files;
    FileDiscovery disc (vols, files, false, false);
    CHECK (vols.resolveAndOpen (opts) && disc.discoverAll ());
    CHECK (vols.hasUnsupportedStorageFormatSelected (opts.volFilter));
    CHECK (vols.at (0).hasOosStorageFormat ());	/* read as the newest format, which has OOS */
    CHECK (withKind (judge (opts, vols, files, disc).notes, "storage_format_unsupported") == 1);
    std::printf ("PASS a negative storage format is not taken for a known one\n");
  }

  void caseChainLoop (const std::string &dir)
  {
    const std::string db = dir + "/l";
    Options opts;
    base (db, 0x07);
    setNextVolume (db, db);
    patchHeader (db, [] (DISK_VOLUME_HEADER *vh) { vh->next_volid = 0; });
    opts.dbArg = db;
    VolumeRepository vols;
    CHECK (vols.resolveAndOpen (opts));
    CHECK (vols.skippedSelectedCount (opts.volFilter) == 1);
    const size_t notes = vols.chainNotes ().size ();
    bool inodeChanged = false;
    (void) vols.rescanLiveVolumes (opts.volFilter, true, inodeChanged);
    CHECK (vols.skippedSelectedCount (opts.volFilter) == 1 && vols.chainNotes ().size () == notes);
    setNextVolume (db, "");
    (void) vols.rescanLiveVolumes (opts.volFilter, true, inodeChanged);
    CHECK (vols.skippedSelectedCount (opts.volFilter) == 0 && vols.chainNotes ().size () == notes - 1);
    std::printf ("PASS a volume chain that loops is reported as incomplete until it is repaired\n");
  }

  /* vol 0 kept its path, the opened volume was moved beside it: the old path of that volume still exists. */
  void caseMovedSecondVolume (const std::string &dir)
  {
    const std::string here = dir + "/here", old = dir + "/old";
    CHECK (::mkdir (here.c_str (), 0755) == 0 && ::mkdir (old.c_str (), 0755) == 0);
    const std::string v0 = here + "/m", v1 = here + "/m_x001", stale = old + "/m_x001";
    for (const std::string &v : {v0, stale, v1})
      {
	base (v, 0x07);
      }
    setNextVolume (v0, stale);
    for (const std::string &v : {stale, v1})
      {
	setNextVolume (v, "", stale);
	patchHeader (v, [] (DISK_VOLUME_HEADER *vh) { vh->volid = 1; });
      }
    Options opts;
    opts.dbArg = v1;
    VolumeRepository vols;
    CHECK (vols.resolveAndOpen (opts));
    CHECK (vols.count () == 2 && vols.skipped ().empty ());
    CHECK (vols.at (1).path () == v1);
    std::printf ("PASS a moved second volume is found from vol 0 beside it\n");
  }

  void caseSectorTablePosition (const std::string &dir)
  {
    const std::string v0 = dir + "/s0", vinf = dir + "/s_vinf";
    Options opts;
    setUp (v0, vinf, opts);
    writeLgat (dir + "/s_lgat", 1);
    patchHeader (v0, [] (DISK_VOLUME_HEADER *vh) { vh->stab_first_page = 0; });
    {
      VolumeRepository vols;
      (void) vols.resolveAndOpen (opts);
      CHECK (vols.count () == 0 && vols.skipped ().size () == 1 && vols.skipped ()[0].cause == SkipCause::Damaged);
    }
    /* newer version, small now but allowed to grow: 31 table pages */
    writeLgat (dir + "/s_lgat", 1, "12.0.0");
    patchHeader (v0, [] (DISK_VOLUME_HEADER *vh) {
      vh->stab_first_page = 1;
      vh->stab_npages = 31;
      vh->sys_lastpage = 31;
      vh->nsect_max = 4000000;
    });
    {
      VolumeRepository vols;
      CHECK (vols.resolveAndOpen (opts) && vols.count () == 1);
      CHECK (vols.at (0).isUnsupportedVersion () && !vols.at (0).stabOutOfRange ());
    }
    patchHeader (v0, [] (DISK_VOLUME_HEADER *vh) { vh->stab_first_page = 0; });
    {
      VolumeRepository vols;
      CHECK (vols.resolveAndOpen (opts) && vols.count () == 1 && vols.at (0).stabOutOfRange ());
    }
    ::unlink ((dir + "/s_lgat").c_str ());
    std::printf ("PASS sector table position and size are checked against page 0 and nsect_max\n");
  }

  /* File type 13 does not exist before format 1; LOB units exist from format 4, LOB files from format 3. */
  void caseFormatOfTypes (const std::string &dir)
  {
    const std::string v0 = dir + "/t0", vinf = dir + "/t_vinf";
    for (int fmt = 0; fmt <= 1; fmt++)
      {
	Options opts;
	setUp (v0, vinf, opts);
	writeFileHeader (v0, 0, 192, FILE_OOS, 102, {{0, 3, 0xFULL}}, 12);
	setFormat (v0, fmt);
	VolumeRepository vols;
	FileRegistry files;
	FileDiscovery disc (vols, files, true, false);
	CHECK (vols.resolveAndOpen (opts) && disc.discoverAll ());
	CHECK ((files.find (0, 192) >= 0) == (fmt == 1));
      }
    Options opts;
    setUp (v0, vinf, opts);
    writeFileHeader (v0, 0, 192, FILE_INTERNAL_LOB, 102, {{0, 3, 0xFULL}}, 12);
    oosPage (v0, 194, 200, 100, 0);
    oosPage (v0, 195, 200, 10, 0x41);
    setFormat (v0, 3);
    VolumeRepository vols;
    FileRegistry files;
    FileDiscovery disc (vols, files, true, false);
    CHECK (vols.resolveAndOpen (opts) && disc.discoverAll ());
    RecordInspector ri (vols, files);
    CHECK (ri.describeSlot (vols.at (0), 194, 1).find ("internal LOB chunk #0") != std::string::npos);
    CHECK (ri.describeSlotShort (vols.at (0), 194, 1).find ("internal LOB chunk #0") != std::string::npos);
    CHECK (ri.describeSlotShort (vols.at (0), 195, 1).find ("OOS record corrupt?") != std::string::npos);
    std::printf ("PASS file types and LOB labels follow the storage format\n");
  }
} // namespace

int main (int argc, char **argv)
{
  if (std::strcmp (argv[0], "cub_server") == 0 || std::strcmp (argv[0], "cub_admin") == 0)
    {
      ::sleep (30);
      return 0;
    }
  const std::string dir = makeScratchDir ("dmg");
  const std::pair<const char *, void (*) (const std::string &)> cases[] = {
      {"oos-slot", caseOosSlot},
      {"unknown-format", caseUnknownFormat},
      {"added-by-vinf", [] (const std::string &d) { caseAddedVolume (d, true); }},
      {"added-by-chain", [] (const std::string &d) { caseAddedVolume (d, false); }},
      {"tracker-read", caseTrackerReadFails},
      {"overflow-key", caseOverflowKeyOwner},
      {"scattered", caseScatteredUnreserved},
      {"untrusted-table", caseUntrustedTable},
      {"exec", caseExec},
      {"catalog", caseCatalogRecords},
      {"system-overflow", caseSystemOverflow},
      {"reused-entry", caseReusedEntry},
      {"mixed-format", caseMixedFormat},
      {"negative-format", caseNegativeFormat},
      {"hidden-format", caseHiddenUnknownFormat},
      {"header-page-type", caseHeaderPageType},
      {"tracker-discarded", caseTrackerBackDiscarded},
      {"utility-beside", caseUtilityBesideServer},
      {"lock-holder", caseUnknownLockHolder},
      {"chain-loop", caseChainLoop},
      {"moved-volume", caseMovedSecondVolume},
      {"sector-table", caseSectorTablePosition},
      {"format-types", caseFormatOfTypes},
  };
  for (const auto &c : cases)
    {
      if (argc < 2 || std::strcmp (argv[1], c.first) == 0)
	{
	  c.second (dir);
	}
    }
  return 0;
}
