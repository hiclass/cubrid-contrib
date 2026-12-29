#include "analysis/DiagnosticsEngine.hpp"
#include "core/Options.hpp"
#include "monitor/ProcessMonitor.hpp"
#include "ondisk/CubridHeaders.hpp"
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
#include <string>
#include <sys/stat.h>
#include <sys/wait.h>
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
} // namespace

int main (int, char **argv)
{
  if (std::strcmp (argv[0], "cub_server") == 0)
    {
      ::sleep (30);
      return 0;
    }
  char tmpl[] = "/tmp/repro-dmg.XXXXXX";
  char *d = ::mkdtemp (tmpl);
  CHECK (d != nullptr);
  const std::string dir (d);
  caseOosSlot (dir);
  caseUnknownFormat (dir);
  caseExec (dir);
  const std::string rm = "rm -rf " + dir;
  (void) !std::system (rm.c_str ());
  return 0;
}
