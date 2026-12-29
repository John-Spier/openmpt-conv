#pragma once
// Included before every N64-Tools source (n64.cmake). mfc_compat/ stands in
// for the little of MFC (and, off Windows, Win32) they use; with
// CONV_N64_MFC they use Microsoft's MFC instead. All system and C++ headers
// they need come first, outside the namespace n64.cmake wraps each library in.
#ifdef CONV_N64_MFC
#ifndef VC_EXTRALEAN
#define VC_EXTRALEAN
#endif
#define _AFX_NO_OLE_SUPPORT
#define _AFX_NO_DB_SUPPORT
#define _AFX_NO_DAO_SUPPORT
#define _ATL_CSTRING_EXPLICIT_CONSTRUCTORS
#include <afxwin.h>
#include <afxext.h>
#include <afxcmn.h>
#endif

#include <algorithm>
#include <cassert>
#include <cctype>
#include <chrono>
#include <cfloat>
#include <climits>
#include <cmath>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <limits>
#include <list>
#include <map>
#include <memory>
#include <numeric>
#include <queue>
#include <random>
#include <set>
#include <sstream>
#include <stack>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>
#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <malloc.h>
#include <sys/stat.h>
#include <sys/types.h>
#ifndef CONV_N64_MFC
#include "mfc_compat/mfc_compat.h"
#endif

// The tools were written for Windows, where long has 32 bits: they compare
// unsigned longs with 0xFFFFFFFF, shift them and let them wrap. Where long
// has 64 bits it becomes int for them (after every system header, so only
// their own code sees this; vendor.py respells long long and long int).
#if !defined(_WIN32) && defined(__SIZEOF_LONG__) && __SIZEOF_LONG__ == 8
#define long int
#endif

// The old VGMTrans helpers name stdext::hash_map, which MSVC no longer has.
namespace stdext
{
template<class Key, class Value, class... Rest>
using hash_map = std::unordered_map<Key, Value, Rest...>;
}

// Message boxes become warnings on stderr; questions get "no".
int ConvN64Message(const char *text, unsigned type);
#undef MessageBox
inline int ConvN64MessageBox(const char *text, const char * = nullptr, unsigned type = 0)
{
	return ConvN64Message(text, type);
}
template<class Window>
inline int ConvN64MessageBox(Window, const char *text, const char * = nullptr, unsigned type = 0)
{
	return ConvN64Message(text, type);
}
#define MessageBox ConvN64MessageBox
#define AfxMessageBox ConvN64MessageBox
