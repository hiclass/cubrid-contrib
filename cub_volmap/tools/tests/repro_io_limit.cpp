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

/* The busy-server rate must stay within --io-limit, and the throttle must keep that rate. */

#include "core/IoThrottle.hpp"

#include <cstdio>
#include <ctime>

using cub_volmap::IoThrottle;

int
main ()
{
  int bad = 0;
  for (int limit = 0; limit <= 400; limit++)
    {
      const int busy = IoThrottle::busyRateMbS (limit);
      if (busy > limit || (limit > 0 && busy < 1) || (limit >= 20 && busy != limit / 4))
	{
	  std::printf ("  FAIL limit %d -> busy rate %d\n", limit, busy);
	  bad++;
	}
    }

  /* 1 MB/s: the first 1 MiB is the burst, the next 2 MiB take about two seconds. */
  IoThrottle t (IoThrottle::busyRateMbS (1));
  struct timespec a{}, b{};
  clock_gettime (CLOCK_MONOTONIC, &a);
  for (int i = 0; i < 3; i++)
    {
      (void) t.consume (1024 * 1024);
    }
  clock_gettime (CLOCK_MONOTONIC, &b);
  const double sec = static_cast<double> (b.tv_sec - a.tv_sec) + static_cast<double> (b.tv_nsec - a.tv_nsec) / 1e9;
  if (sec < 1.8)
    {
      std::printf ("  FAIL 3 MiB at 1 MB/s took %.2fs\n", sec);
      bad++;
    }
  std::printf ("repro_io_limit: %s\n", bad == 0 ? "ok" : "FAIL");
  return bad == 0 ? 0 : 1;
}
