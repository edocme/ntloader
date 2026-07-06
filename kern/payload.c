/*
 *  ntloader  --  Microsoft Windows NT6+ loader
 *  Copyright (C) 2025  A1ive.
 *
 *  ntloader is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published
 *  by the Free Software Foundation, either version 3 of the License,
 *  or (at your option) any later version.
 *
 *  ntloader is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License
 *  along with ntloader.  If not, see <http://www.gnu.org/licenses/>.
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <strings.h>
#include <wchar.h>
#include "vdisk.h"
#include "cpio.h"
#include "ntloader.h"
#include "bcd.h"
#include "cmdline.h"
#include "efi.h"
#include "efifile.h"

#ifdef __x86_64__
extern unsigned char
__i386_bcd_raw[] __attribute__ ((section (".bcd"), aligned (512)));
extern unsigned int __i386_bcd_raw_len;
#define BCD_RAW __i386_bcd_raw
#define BCD_LEN __i386_bcd_raw_len
#else
#include "bcd_raw.h"
#define BCD_RAW bcd_raw
#define BCD_LEN bcd_raw_len
#endif

/**
 * Read virtual file from memory
 *
 * @v file		Virtual file
 * @v data		Data buffer
 * @v offset		Offset
 * @v len		Length
 */
static void read_mem_file (struct vdisk_file *file, void *data,
                           size_t offset, size_t len)
{
    memcpy (data, (file->opaque + offset), len);
}

/**
 * Get architecture-specific boot filename
 *
 * @ret bootarch	Architecture-specific boot filename
 */
static const CHAR16 *efi_bootarch (void)
{
    static const CHAR16 bootarch_full[] = EFI_REMOVABLE_MEDIA_FILE_NAME;
    const CHAR16 *tmp;
    const CHAR16 *bootarch = bootarch_full;

    for (tmp = bootarch_full ; *tmp ; tmp++)
    {
        if (*tmp == L'\\')
            bootarch = (tmp + 1);
    }
    return bootarch;
}

/**
 * File handler
 *
 * @v name		File name
 * @v data		File data
 * @v len		Length
 * @ret rc		Return status code
 */
static int add_file (const char *name, void *data, size_t len)
{
    char bootarch[32];

    snprintf (bootarch, sizeof (bootarch), "%ls", efi_bootarch());

    vdisk_add_file (name, data, len, read_mem_file);

    /* Check for special-case files */
    if ((efi_systab && strcasecmp (name, bootarch) == 0) ||
        (!efi_systab && strcasecmp (name, "bootmgr.exe") == 0))
    {
        DBG ("...found bootmgr file %s\n", name);
        nt_cmdline->bootmgr_length = len;
        nt_cmdline->bootmgr = data;
    }

    /* Check for custom BCD file in initrd */
    if (nt_cmdline->bcd_name[0] &&
        strcasecmp (name, nt_cmdline->bcd_name) == 0)
    {
        DBG ("...found custom BCD in initrd: %s (size %zu)\n", name, len);
        nt_cmdline->bcd = data;
        nt_cmdline->bcd_length = len;
    }

    return 0;
}

/**
 * Load BCD from ESP via EFI Simple File System Protocol
 *
 * @ret rc		0 on success
 */
static int load_bcd_from_esp (void)
{
    void *data;
    UINTN len;

    if (!efi_systab)
        return -1;

    DBG ("...trying to load BCD '%s' from ESP\n", nt_cmdline->bcd_name);
    if (efi_load_sfs_file (efi_image_handle, nt_cmdline->bcd_name,
                           &data, &len) != 0)
    {
        DBG ("...BCD '%s' not found on ESP\n", nt_cmdline->bcd_name);
        return -1;
    }

    /* Add to vdisk so bootmgr can see it */
    vdisk_add_file ("BCD", data, len, read_mem_file);
    nt_cmdline->bcd = data;
    nt_cmdline->bcd_length = len;
    DBG ("...loaded custom BCD from ESP: %llu bytes\n", (unsigned long long) len);
    return 0;
}

/**
 * Load default built-in BCD
 */
static void load_default_bcd (void)
{
    nt_cmdline->bcd_length = BCD_LEN;
    nt_cmdline->bcd = BCD_RAW;
    DBG ("...load built-in BCD @%p [%x]\n", BCD_RAW, BCD_LEN);
    vdisk_add_file ("BCD", BCD_RAW, BCD_LEN, read_mem_file);
}

/**
 * Extract cpio initrd
 *
 * @v ptr		Initrd data
 * @v len		Initrd length
 */
void extract_initrd (void *ptr, size_t len)
{
    if (nt_cmdline->bcd_name[0])
    {
        DBG ("...custom BCD mode: source=%d path='%s'\n",
             nt_cmdline->bcd_source, nt_cmdline->bcd_name);

        nt_cmdline->bcd = NULL;
        nt_cmdline->bcd_length = 0;

        /* Source 3: disk partition (hdX,gptY)/ — not yet supported */
        if (nt_cmdline->bcd_source == 3)
        {
            die ("BCD '%s' on disk partition is not supported yet\n",
                 nt_cmdline->bcd_name);
        }

        /* Extract initrd files first (search in initrd) */
        if (cpio_extract (ptr, len, add_file) != 0)
            die ("FATAL: could not extract initrd files\n");

        /* Source 1 (mem): only search initrd, no fallback to ESP */
        if (nt_cmdline->bcd_source == 1)
        {
            if (!nt_cmdline->bcd)
            {
                die ("BCD '%s' not found in initrd\n",
                     nt_cmdline->bcd_name);
            }
            goto done;
        }

        /* Source 2 (/path or $root/path): uuid device → root → ESP */
        if (!nt_cmdline->bcd)
        {
            DBG ("...BCD not found in initrd, trying ESP\n");
            if (load_bcd_from_esp () != 0)
            {
                die ("BCD '%s' not found in initrd or ESP\n",
                     nt_cmdline->bcd_name);
            }
        }
    }
    else
    {
        /* No bcd= parameter: load built-in BCD and extract initrd */
        load_default_bcd ();
        if (cpio_extract (ptr, len, add_file) != 0)
            die ("FATAL: could not extract initrd files\n");
    }

done:
    if (!nt_cmdline->bootmgr)
        die ("FATAL: no bootmgr\n");

    bcd_patch_data ();
}
