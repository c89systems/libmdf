#ifndef MDF_PAGER_FORMAT_H
#define MDF_PAGER_FORMAT_H

#include "libmdf/mdf.h"
#include <string.h>

/* Shared by the library and the CLI before applying a literal wrap override. */
static mdf_pager_format mdf_pager_detect_format(const char *name)
{
    const char *ext;

    ext = strrchr(name, '.');
    if (ext && (ext[1] == 'm' || ext[1] == 'M') && (ext[2] == 'd' || ext[2] == 'D') &&
        !ext[3]) return MDF_PAGER_FORMAT_MARKDOWN;
    if (ext && (ext[1] == 't' || ext[1] == 'T') && (ext[2] == 'x' || ext[2] == 'X') &&
        (ext[3] == 't' || ext[3] == 'T') && !ext[4]) return MDF_PAGER_FORMAT_TEXT;
    return MDF_PAGER_FORMAT_RAW;
}

#endif
