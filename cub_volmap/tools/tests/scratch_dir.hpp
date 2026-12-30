/* Scratch directory of a reproducer: under $TMPDIR (default /tmp), removed when the process exits,
   also through a failed check. check-repros.sh points TMPDIR at its own directory, so nothing is left
   after a crash either. */
#ifndef VOLMAP_TESTS_SCRATCH_DIR_HPP
#define VOLMAP_TESTS_SCRATCH_DIR_HPP

#include <cstdio>
#include <cstdlib>
#include <ftw.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

inline std::string &scratchDirPath ()
{
  static std::string path;
  return path;
}

inline pid_t &scratchDirOwner ()
{
  static pid_t pid = -1;
  return pid;
}

/* No shell: $TMPDIR can hold any character. Symbolic links are removed, not followed. */
inline void removeTree (const std::string &dir)
{
  (void) ::nftw (dir.c_str (), [] (const char *p, const struct stat *, int, struct FTW *) { return ::remove (p); }, 16,
		 FTW_DEPTH | FTW_PHYS);
}

inline void removeScratchDir ()
{
  if (::getpid () == scratchDirOwner ())	/* not in a forked child */
    {
      removeTree (scratchDirPath ());
    }
}

/* Once per process. */
inline std::string makeScratchDir (const char *tag)
{
  const char *base = std::getenv ("TMPDIR");
  std::string tmpl = std::string ((base != nullptr && *base != '\0') ? base : "/tmp") + "/volmap-" + tag + ".XXXXXX";
  if (::mkdtemp (&tmpl[0]) == nullptr)
    {
      std::perror (tmpl.c_str ());
      std::exit (2);
    }
  scratchDirPath () = tmpl;
  scratchDirOwner () = ::getpid ();
  std::atexit (removeScratchDir);
  return tmpl;
}

#endif
