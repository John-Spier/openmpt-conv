/* Stand-in for <shellapi.h> outside Windows (see windows.h here). */
#ifndef CONV_SPD_COMPAT_SHELLAPI_H
#define CONV_SPD_COMPAT_SHELLAPI_H
#include "windows.h"
static inline wchar_t **CommandLineToArgvW(const wchar_t *line, int *argc)
{
	(void)line;
	*argc = 0;
	return NULL;
}
#endif
