#pragma once
// The Win32 types and functions the N64 Soundbank Tool's libraries use, for
// systems without Windows (mfc_compat.h includes this; n64.cmake puts this
// folder on the include path only there, so its windows.h, shlwapi.h and
// malloc.h stand in for the system's). Files go through the C library.
// Starting programs (the tools' external compressors) always fails.
#include <cctype>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <strings.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

typedef int BOOL;
typedef unsigned char BYTE;
typedef unsigned char byte;
typedef unsigned short WORD;
typedef unsigned short USHORT;
typedef short SHORT;
typedef uint32_t DWORD;
typedef unsigned int UINT;
typedef int32_t LONG;
typedef uint32_t ULONG;
typedef intptr_t INT_PTR;
typedef uintptr_t UINT_PTR;
typedef intptr_t LPARAM;
typedef uintptr_t WPARAM;
typedef long HRESULT;
typedef void *HANDLE;
typedef void *HWND;
typedef void *HINSTANCE;
typedef char TCHAR;
typedef char CHAR;
typedef wchar_t WCHAR;
typedef char *LPSTR;
typedef const char *LPCSTR;
typedef char *PTSTR;
typedef const char *PCTSTR;
typedef char *LPTSTR;
typedef const char *LPCTSTR;
typedef void *LPVOID;
typedef DWORD *LPDWORD;
typedef long long INT64;
typedef unsigned long long UINT64;
#ifndef TRUE
#define TRUE 1
#define FALSE 0
#endif
#define MAX_PATH 260
#ifndef _MAX_PATH
#define _MAX_PATH 260
#endif
#define IDOK 1
#define IDCANCEL 2
#define IDYES 6
#define IDNO 7
#define MB_OK 0x0
#define MB_OKCANCEL 0x1
#define MB_YESNOCANCEL 0x3
#define MB_YESNO 0x4
#define MB_ICONERROR 0x10
#define MB_ICONWARNING 0x30
#define MB_ICONINFORMATION 0x40
#define SW_HIDE 0
#define SW_SHOW 5
#define OFN_HIDEREADONLY 0x4
#define OFN_OVERWRITEPROMPT 0x2
#define OFN_FILEMUSTEXIST 0x1000
#define OFN_PATHMUSTEXIST 0x800
#define INVALID_FILE_ATTRIBUTES 0xFFFFFFFFu
#define FILE_ATTRIBUTE_DIRECTORY 0x10
#define FILE_ATTRIBUTE_NORMAL 0x80
#define FILE_SHARE_READ 0x1
#define FILE_SHARE_WRITE 0x2
#define GENERIC_READ 0x80000000u
#define GENERIC_WRITE 0x40000000u
#define CREATE_ALWAYS 2
#define OPEN_EXISTING 3
#define OPEN_ALWAYS 4
#define INVALID_HANDLE_VALUE (reinterpret_cast<HANDLE>(static_cast<intptr_t>(-1)))
#define STARTF_USESHOWWINDOW 0x1
#define STARTF_USESTDHANDLES 0x100
#define CREATE_DEFAULT_ERROR_MODE 0x04000000
#define STILL_ACTIVE 259
#define INFINITE 0xFFFFFFFFu
#define S_OK 0
#define _T(x) x
#define TEXT(x) x
#define __declspec(x)
#define __forceinline inline
#define __cdecl
#define __stdcall
#define WINAPI
#define CALLBACK

inline int _stricmp(const char *a, const char *b) { return strcasecmp(a, b); }
inline int stricmp(const char *a, const char *b) { return strcasecmp(a, b); }
inline int strcmpi(const char *a, const char *b) { return strcasecmp(a, b); }
inline int _strcmpi(const char *a, const char *b) { return strcasecmp(a, b); }
inline int _strnicmp(const char *a, const char *b, size_t n) { return strncasecmp(a, b, n); }
inline int strnicmp(const char *a, const char *b, size_t n) { return strncasecmp(a, b, n); }
inline char *_strdup(const char *s) { return strdup(s); }
inline char *_strlwr(char *s)
{
	for(char *p = s; *p; ++p) *p = static_cast<char>(tolower(static_cast<unsigned char>(*p)));
	return s;
}
inline char *_strupr(char *s)
{
	for(char *p = s; *p; ++p) *p = static_cast<char>(toupper(static_cast<unsigned char>(*p)));
	return s;
}
// Like the C runtime's: negative numbers get a sign only in base 10.
inline char *_itoa(int value, char *out, int radix)
{
	if(radix < 2 || radix > 36)
	{
		out[0] = 0;
		return out;
	}
	unsigned int n = (radix == 10 && value < 0) ? 0u - static_cast<unsigned int>(value) : static_cast<unsigned int>(value);
	char digits[40];
	int length = 0;
	do
	{
		digits[length++] = "0123456789abcdefghijklmnopqrstuvwxyz"[n % static_cast<unsigned int>(radix)];
		n /= static_cast<unsigned int>(radix);
	} while(n);
	char *p = out;
	if(radix == 10 && value < 0)
		*p++ = '-';
	while(length)
		*p++ = digits[--length];
	*p = 0;
	return out;
}
inline char *itoa(int value, char *out, int radix) { return _itoa(value, out, radix); }
inline long long _atoi64(const char *s) { return std::strtoll(s, nullptr, 10); }
inline unsigned long long _strtoui64(const char *s, char **end, int base) { return std::strtoull(s, end, base); }
inline int fopen_s(FILE **f, const char *name, const char *mode)
{
	*f = std::fopen(name, mode);
	return *f ? 0 : errno;
}
inline int strcpy_s(char *d, size_t n, const char *s)
{
	std::snprintf(d, n, "%s", s);
	return 0;
}
template<size_t N>
inline int strcpy_s(char (&d)[N], const char *s)
{
	return strcpy_s(d, N, s);
}
inline int strcat_s(char *d, size_t n, const char *s)
{
	const size_t length = std::strlen(d);
	if(length < n)
		std::snprintf(d + length, n - length, "%s", s);
	return 0;
}
template<size_t N>
inline int strcat_s(char (&d)[N], const char *s)
{
	return strcat_s(d, N, s);
}
#define ZeroMemory(p, n) std::memset((p), 0, (n))
#define CopyMemory(d, s, n) std::memcpy((d), (s), (n))

inline BOOL DeleteFile(const char *path) { return std::remove(path) == 0; }
inline BOOL SetCurrentDirectory(const char *path) { return chdir(path) == 0; }
inline DWORD GetCurrentDirectory(DWORD size, char *out) { return getcwd(out, size) ? static_cast<DWORD>(std::strlen(out)) : 0; }
inline DWORD GetFileAttributes(const char *path)
{
	std::error_code ec;
	const auto status = std::filesystem::status(path, ec);
	if(ec || !std::filesystem::exists(status))
		return INVALID_FILE_ATTRIBUTES;
	return std::filesystem::is_directory(status) ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
}
inline BOOL CopyFile(const char *from, const char *to, BOOL failIfExists)
{
	std::error_code ec;
	return std::filesystem::copy_file(from, to, failIfExists ? std::filesystem::copy_options::none : std::filesystem::copy_options::overwrite_existing, ec);
}
inline void Sleep(DWORD) {}
#define GetCurrentDirectoryA GetCurrentDirectory
#define SetCurrentDirectoryA SetCurrentDirectory
#define DeleteFileA DeleteFile

inline DWORD GetModuleFileName(void *, char *out, DWORD size)
{
	if(!size)
		return 0;
#ifdef __APPLE__
	uint32_t length = size;
	if(_NSGetExecutablePath(out, &length) != 0)
		return 0;
	return static_cast<DWORD>(std::strlen(out));
#else
	const ssize_t n = readlink("/proc/self/exe", out, size - 1);
	if(n <= 0)
		return 0;
	out[n] = 0;
	return static_cast<DWORD>(n);
#endif
}
#define GetModuleFileNameA GetModuleFileName

// Processes: the libraries start external compressors (7z, gzip, RNC
// packers) only when writing; here that always fails.
struct SECURITY_ATTRIBUTES
{
	DWORD nLength;
	void *lpSecurityDescriptor;
	BOOL bInheritHandle;
};
struct STARTUPINFO
{
	DWORD cb;
	DWORD dwFlags;
	WORD wShowWindow;
	HANDLE hStdInput, hStdOutput, hStdError;
};
struct PROCESS_INFORMATION
{
	HANDLE hProcess, hThread;
	DWORD dwProcessId, dwThreadId;
};
inline BOOL CreateProcess(const char *, char *, SECURITY_ATTRIBUTES *, SECURITY_ATTRIBUTES *, BOOL, DWORD, void *, const char *, STARTUPINFO *, PROCESS_INFORMATION *info)
{
	if(info)
		*info = {};
	return FALSE;
}
inline DWORD WaitForSingleObject(HANDLE, DWORD) { return 0xFFFFFFFFu; }
inline BOOL GetExitCodeProcess(HANDLE, DWORD *) { return FALSE; }
inline BOOL TerminateProcess(HANDLE, UINT) { return FALSE; }
inline BOOL CloseHandle(HANDLE) { return FALSE; }
inline HANDLE CreateFile(const char *, DWORD, DWORD, SECURITY_ATTRIBUTES *, DWORD, DWORD, HANDLE) { return INVALID_HANDLE_VALUE; }
