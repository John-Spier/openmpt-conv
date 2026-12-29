/* Stand-in for <windows.h> outside Windows, for PSF SPU Player's SPU dump
   converter (spudump_convert.c), which spd_psf.c builds unchanged. The
   converter calls only its capture and file-building code; the command line,
   folder and archive helpers that use these functions are never called, so
   each stub fails. */
#ifndef CONV_SPD_COMPAT_WINDOWS_H
#define CONV_SPD_COMPAT_WINDOWS_H

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <wchar.h>

typedef uint32_t DWORD;
typedef int BOOL;
typedef void *HANDLE;
typedef void *HLOCAL;
typedef void *HMODULE;
typedef wchar_t *LPWSTR;

#define FALSE 0
#define TRUE 1
#define MAX_PATH 4096
#define INFINITE 0xFFFFFFFFu
#define INVALID_HANDLE_VALUE ((HANDLE)(intptr_t)-1)
#define INVALID_FILE_ATTRIBUTES 0xFFFFFFFFu
#define FILE_ATTRIBUTE_READONLY 0x1u
#define FILE_ATTRIBUTE_DIRECTORY 0x10u
#define FILE_ATTRIBUTE_REPARSE_POINT 0x400u
#define CREATE_NO_WINDOW 0x08000000u
#define CP_ACP 0u
#define WC_NO_BEST_FIT_CHARS 0x400u
#define ATTACH_PARENT_PROCESS ((DWORD)-1)

typedef struct
{
	DWORD dwFileAttributes;
	char cFileName[MAX_PATH];
} WIN32_FIND_DATAA;
typedef struct
{
	DWORD cb;
} STARTUPINFOA;
typedef struct
{
	HANDLE hProcess, hThread;
} PROCESS_INFORMATION;

#define ZeroMemory(p, n) memset((p), 0, (n))
#define _stricmp strcasecmp
#define _strnicmp strncasecmp
#define _strdup convSpdStrdup
static inline char *convSpdStrdup(const char *s)
{
	const size_t n = strlen(s) + 1;
	char *d = (char *)malloc(n);
	if(d) memcpy(d, s, n);
	return d;
}

static inline DWORD GetTickCount(void) { return (DWORD)((double)clock() * 1000.0 / CLOCKS_PER_SEC); }
static inline DWORD GetFileAttributesA(const char *p) { (void)p; return INVALID_FILE_ATTRIBUTES; }
static inline BOOL SetFileAttributesA(const char *p, DWORD a) { (void)p, (void)a; return FALSE; }
static inline BOOL CreateDirectoryA(const char *p, void *s) { (void)p, (void)s; return FALSE; }
static inline BOOL RemoveDirectoryA(const char *p) { (void)p; return FALSE; }
static inline BOOL DeleteFileA(const char *p) { (void)p; return FALSE; }
static inline HANDLE FindFirstFileA(const char *p, WIN32_FIND_DATAA *d) { (void)p, (void)d; return INVALID_HANDLE_VALUE; }
static inline BOOL FindNextFileA(HANDLE h, WIN32_FIND_DATAA *d) { (void)h, (void)d; return FALSE; }
static inline BOOL FindClose(HANDLE h) { (void)h; return FALSE; }
static inline DWORD GetFullPathNameA(const char *p, DWORD n, char *out, char **part) { (void)p, (void)n, (void)out, (void)part; return 0; }
static inline DWORD GetTempPathA(DWORD n, char *out) { (void)n, (void)out; return 0; }
static inline DWORD GetModuleFileNameA(HMODULE m, char *out, DWORD n) { (void)m, (void)out, (void)n; return 0; }
static inline DWORD SearchPathA(const char *a, const char *b, const char *c, DWORD n, char *out, char **part) { (void)a, (void)b, (void)c, (void)n, (void)out, (void)part; return 0; }
static inline DWORD GetEnvironmentVariableA(const char *name, char *out, DWORD n) { (void)name, (void)out, (void)n; return 0; }
static inline DWORD GetWindowsDirectoryA(char *out, DWORD n) { (void)out, (void)n; return 0; }
static inline DWORD GetSystemDirectoryA(char *out, DWORD n) { (void)out, (void)n; return 0; }
static inline DWORD GetCurrentProcessId(void) { return 0; }
static inline BOOL CreateProcessA(const char *a, char *b, void *c, void *d, BOOL e, DWORD f, void *g, const char *h, STARTUPINFOA *i, PROCESS_INFORMATION *j) { (void)a, (void)b, (void)c, (void)d, (void)e, (void)f, (void)g, (void)h, (void)i, (void)j; return FALSE; }
static inline DWORD WaitForSingleObject(HANDLE h, DWORD ms) { (void)h, (void)ms; return 0; }
static inline BOOL GetExitCodeProcess(HANDLE h, DWORD *code) { (void)h; *code = 1; return FALSE; }
static inline BOOL CloseHandle(HANDLE h) { (void)h; return FALSE; }
static inline BOOL AttachConsole(DWORD id) { (void)id; return FALSE; }
static inline BOOL AllocConsole(void) { return FALSE; }
static inline BOOL FreeConsole(void) { return FALSE; }
static inline HLOCAL LocalFree(HLOCAL p) { (void)p; return NULL; }
static inline wchar_t *GetCommandLineW(void) { static wchar_t empty[1]; return empty; }
static inline DWORD GetShortPathNameW(const wchar_t *a, wchar_t *b, DWORD n) { (void)a, (void)b, (void)n; return 0; }
static inline int WideCharToMultiByte(unsigned cp, DWORD flags, const wchar_t *in, int n, char *out, int size, const char *def, BOOL *lossy)
{
	(void)cp, (void)flags, (void)in, (void)n, (void)def;
	if(lossy) *lossy = FALSE;
	if(out && size > 0) out[0] = '\0';
	return 1;
}

#endif
