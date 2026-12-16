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
 * ELF - the mapped libcubrid.so: its base in the target and symbol lookups
 */

#include "ctv.h"

/* --------------------------------------------------------------- ELF side */

/* the library file, mapped read-only once and shared by every lookup */
static struct
{
  char path[4096];
  unsigned char *m;
  uint64_t size;
} elf_file;

static int
elf_map (const char *lib)
{
  int fd;
  struct stat st;
  void *m;

  if (elf_file.m != NULL && strcmp (elf_file.path, lib) == 0)
    {
      return ELF_OK;
    }
  if (elf_file.m != NULL)
    {
      munmap (elf_file.m, (size_t) elf_file.size);
      elf_file.m = NULL;
    }
  fd = open (lib, O_RDONLY);
  if (fd < 0)
    {
      return ELF_NOFILE;
    }
  if (fstat (fd, &st) != 0 || (size_t) st.st_size < sizeof (Elf64_Ehdr))
    {
      close (fd);
      return ELF_BAD;
    }
  m = mmap (NULL, (size_t) st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
  close (fd);
  if (m == MAP_FAILED)
    {
      return ELF_BAD;
    }
  snprintf (elf_file.path, sizeof (elf_file.path), "%s", lib);
  elf_file.m = m;
  elf_file.size = (uint64_t) st.st_size;
  return ELF_OK;
}

/* I-13: the header's identity and its table offsets fit and are aligned */
static int
elf_hdr_ok (const Elf64_Ehdr * eh, uint64_t fsz)
{
  return !(memcmp (eh->e_ident, ELFMAG, SELFMAG) != 0
	   || eh->e_ident[EI_CLASS] != ELFCLASS64
	   || eh->e_phentsize != sizeof (Elf64_Phdr)
	   || eh->e_shentsize != sizeof (Elf64_Shdr)
	   || eh->e_phoff > fsz || eh->e_phoff % 8 != 0
	   || (uint64_t) eh->e_phnum * sizeof (Elf64_Phdr) > fsz - eh->e_phoff
	   || eh->e_shoff > fsz || eh->e_shoff % 8 != 0
	   || (uint64_t) eh->e_shnum * sizeof (Elf64_Shdr) > fsz - eh->e_shoff);
}

/* vaddr of the PT_LOAD at file offset 0, or 0 */
static uint64_t
elf_load0 (const unsigned char *m, const Elf64_Ehdr * eh)
{
  const Elf64_Phdr *ph = (const Elf64_Phdr *) (m + eh->e_phoff);
  int i;

  for (i = 0; i < eh->e_phnum; i++)
    {
      if (ph[i].p_type == PT_LOAD && ph[i].p_offset == 0)
	{
	  return ph[i].p_vaddr;
	}
    }
  return 0;
}

/* a symbol table section and its string table, both checked against the
 * file; 0 when usable */
static int
elf_symtab_ok (const Elf64_Shdr * sh, int i, const Elf64_Ehdr * eh, uint64_t fsz)
{
  uint64_t stroff, strsz;

  if (sh[i].sh_type != SHT_SYMTAB && sh[i].sh_type != SHT_DYNSYM)
    {
      return -1;
    }
  if (sh[i].sh_entsize != sizeof (Elf64_Sym) || sh[i].sh_link >= eh->e_shnum
      || sh[i].sh_offset > fsz || sh[i].sh_offset % 8 != 0 || sh[i].sh_size > fsz - sh[i].sh_offset)
    {
      return -1;
    }
  stroff = sh[sh[i].sh_link].sh_offset;
  strsz = sh[sh[i].sh_link].sh_size;
  if (stroff > fsz || strsz > fsz - stroff || strsz == 0)
    {
      return -1;
    }
  return 0;
}

/* the defined symbol 'want' in one table; 1 when found */
static int
elf_symtab_find (const Elf64_Sym * sym, uint64_t nsym, const char *strtab,
		 uint64_t strsz, const char *want, uint64_t * value)
{
  uint64_t k;

  for (k = 0; k < nsym; k++)
    {
      if (sym[k].st_shndx == SHN_UNDEF || sym[k].st_name == 0
	  || sym[k].st_name >= strsz)
	{
	  continue;
	}
      if (strncmp (strtab + sym[k].st_name, want,
		   strsz - sym[k].st_name) == 0
	  && strlen (want) < strsz - sym[k].st_name)
	{
	  *value = sym[k].st_value;
	  return 1;
	}
    }
  return 0;
}

/* link-time address of a defined symbol + vaddr of the PT_LOAD at file
 * offset 0 (load-bias computation); .dynsym and .symtab are both scanned.
 * I-13: every table offset is checked against the file size, and is
 * aligned for its entries (the image is read through them in place). */
int
elf_lookup (const char *lib, const char *want, uint64_t * value,
	    uint64_t * load0_vaddr)
{
  unsigned char *m;
  Elf64_Ehdr *eh;
  Elf64_Shdr *sh;
  uint64_t fsz;
  int i, found = 0, rc = elf_map (lib);

  if (rc != ELF_OK)
    {
      return rc;
    }
  m = elf_file.m;
  eh = (Elf64_Ehdr *) m;
  fsz = elf_file.size;
  if (!elf_hdr_ok (eh, fsz))
    {
      return ELF_BAD;
    }

  *load0_vaddr = elf_load0 (m, eh);

  sh = (Elf64_Shdr *) (m + eh->e_shoff);
  for (i = 0; i < eh->e_shnum && !found; i++)
    {
      const Elf64_Shdr *st;

      if (elf_symtab_ok (sh, i, eh, fsz) != 0)
	{
	  continue;
	}
      st = &sh[sh[i].sh_link];
      found = elf_symtab_find ((const Elf64_Sym *) (m + sh[i].sh_offset),
			       sh[i].sh_size / sh[i].sh_entsize,
			       (const char *) (m + st->sh_offset), st->sh_size,
			       want, value);
    }
  return found ? ELF_OK : ELF_NOSYM;
}

/* skip the rest of a maps line too long for the buffer; 1 when skipped */
static int
maps_skip_long (const char *line, FILE * f)
{
  int ch;

  if (strchr (line, '\n') != NULL || feof (f))
    {
      return 0;
    }
  while ((ch = fgetc (f)) != EOF && ch != '\n')
    {
      ;				/* longer than any path: not ours, skip it whole */
    }
  return 1;
}

/* the 6th maps field (the path, may contain spaces) */
static char *
maps_path_field (char *line)
{
  char *p = line;
  int fld;

  for (fld = 0; fld < 5; fld++)
    {
      while (*p != '\0' && *p != ' ' && *p != '\t')
	{
	  p++;
	}
      while (*p == ' ' || *p == '\t')
	{
	  p++;
	}
    }
  return p;
}

/* trim the path's line end; 1 when it was " (deleted)" (cut off as well) */
static int
maps_trim_path (char *p)
{
  size_t len = strlen (p);
  int is_del;

  while (len > 0 && (p[len - 1] == '\n' || p[len - 1] == ' '))
    {
      p[--len] = '\0';
    }
  is_del = len > 10 && strcmp (p + len - 10, " (deleted)") == 0;
  if (is_del)
    {
      p[len - 10] = '\0';	/* the path as it was mapped */
    }
  return is_del;
}

/* the mapping's path when its basename is libcubrid.so[.*], or NULL */
static char *
maps_lib_path (char *line, uint64_t * start, int *is_del)
{
  char *p, *bn;

  if (strstr (line, "libcubrid.so") == NULL
      || sscanf (line, "%lx", start) != 1)
    {
      return NULL;
    }
  p = maps_path_field (line);
  if (*p != '/')
    {
      return NULL;
    }
  *is_del = maps_trim_path (p);
  bn = strrchr (p, '/');
  bn = (bn != NULL) ? bn + 1 : p;
  if (strncmp (bn, "libcubrid.so", 12) != 0
      || (bn[12] != '\0' && bn[12] != '.'))
    {
      return NULL;
    }
  return p;
}

/* lowest mapping of libcubrid.so (basename-prefix matched) and its path */
int
find_lib_base (int pid, uint64_t * base, char *path, size_t pathn,
	       char *range, size_t rangen)
{
  char mp[64], line[PATH_MAX + 512];	/* a maps line: fields + a full path */
  FILE *f;
  uint64_t best = 0, dbest = 0;
  int got = 0, deleted = 0;
  char dpath[PATH_MAX + 512] = "", drange[64] = "";

  snprintf (mp, sizeof (mp), "/proc/%d/maps", pid);
  f = fopen (mp, "r");
  if (f == NULL)
    {
      return LIB_NOMAPS;
    }
  range[0] = '\0';
  while (fgets (line, sizeof (line), f) != NULL)
    {
      uint64_t start;
      char *p;
      int is_del;

      if (maps_skip_long (line, f))
	{
	  continue;
	}
      p = maps_lib_path (line, &start, &is_del);
      if (p == NULL)
	{
	  continue;
	}
      if (is_del)
	{
	  /* replaced on disk: still readable through map_files (lowest
	   * mapping = ELF header) */
	  if (!deleted || start < dbest)
	    {
	      dbest = start;
	      snprintf (drange, sizeof (drange), "%.*s",
			(int) strcspn (line, " "), line);
	      snprintf (dpath, sizeof (dpath), "%s", p);
	    }
	  deleted = 1;
	  continue;
	}
      if (!got || start < best)
	{
	  best = start;
	  got = 1;
	  snprintf (path, pathn, "%s", p);
	  snprintf (range, rangen, "%.*s", (int) strcspn (line, " "), line);
	}
    }
  fclose (f);
  if (!got)
    {
      if (deleted)
	{
	  *base = dbest;
	  snprintf (path, pathn, "%s", dpath);
	  snprintf (range, rangen, "%s", drange);
	}
      return deleted ? LIB_DELETED : LIB_NONE;
    }
  *base = best;
  return LIB_OK;
}
