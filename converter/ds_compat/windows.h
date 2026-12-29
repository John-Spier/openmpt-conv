// in_xsf's DeSmuME core includes <windows.h> everywhere but outside Windows
// needs only these declarations (convert.h's string helpers, which the core
// never calls). ds.cmake puts this folder on its include path there.
#pragma once
#define CP_UTF8 65001
int MultiByteToWideChar(unsigned codePage, unsigned long flags, const char *src, int srcLength, wchar_t *dst, int dstLength);
int WideCharToMultiByte(unsigned codePage, unsigned long flags, const wchar_t *src, int srcLength, char *dst, int dstLength, const char *defaultChar, int *usedDefault);
