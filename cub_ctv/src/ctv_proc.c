/*
 * Copyright 2008 Search Solution Corporation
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
 *
 */

/*
 * servers - running cub_server processes from procfs
 */

#include "ctv.h"

/* ------------------------------------------------------- target finding */

/* pid as a server entry (db = first argument); 0 when it is a cub_server */
int
server_by_pid (int pid, SERVER * out)
{
  char path[300], buf[4096];
  int got, i;

  snprintf (path, sizeof (path), "/proc/%d/comm", pid);
  if (pid <= 0 || read_small (path, buf, sizeof (buf)) < 0)
    {
      return -1;
    }
  buf[strcspn (buf, "\n")] = '\0';
  snprintf (path, sizeof (path), "/proc/%d/cmdline", pid);
  if (strcmp (buf, "cub_server") != 0
      || (got = read_small (path, buf, sizeof (buf))) < 0)
    {
      return -1;
    }
  out->pid = pid;
  snprintf (path, sizeof (path), "/proc/%d/mem", pid);
  {
    int fd = open (path, O_RDONLY);	/* the ptrace read check, nothing read */

    out->readable = fd >= 0;
    if (fd >= 0)
      {
	close (fd);
      }
  }
  snprintf (out->db, sizeof (out->db), "?");
  for (i = 0; i + 1 < got; i++)
    {
      if (buf[i] == '\0')
	{
	  snprintf (out->db, sizeof (out->db), "%s", buf + i + 1);
	  text_sanitize (out->db);
	  break;
	}
    }
  return 0;
}

/* the state letter and start time (clock ticks after boot) of process pid
 * from /proc/<pid>/stat: 0, or -1 when there is no such process */
int
proc_state_start (int pid, char *state, unsigned long long *start)
{
  char path[64], buf[1024], *p;
  int k;

  snprintf (path, sizeof (path), "/proc/%d/stat", pid);
  if (pid <= 0 || read_small (path, buf, sizeof (buf)) < 0 || (p = strrchr (buf, ')')) == NULL
      || p[1] != ' ' || p[2] == '\0')
    {
      return -1;
    }
  *state = p[2];
  /* p + 3 is the space before field 4; each step reaches the space before
   * the next field: 18 steps to the one before field 22 (starttime) */
  for (p += 3, k = 0; k < 18 && p != NULL; k++)
    {
      p = strchr (p + 1, ' ');
    }
  if (p == NULL)
    {
      return -1;
    }
  *start = strtoull (p + 1, NULL, 10);
  return 0;
}

int
list_servers (SERVER * out, int max)
{
  DIR *d = opendir ("/proc");
  struct dirent *e;
  int n = 0;

  if (d == NULL)
    {
      return 0;
    }
  while ((e = readdir (d)) != NULL && n < max)
    {
      n += server_by_pid (atoi (e->d_name), &out[n]) == 0;
    }
  closedir (d);
  return n;
}
