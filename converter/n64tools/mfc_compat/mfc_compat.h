#pragma once
// A stand-in for the parts of MFC that the N64 Soundbank Tool's libraries
// use (n64.cmake; the default everywhere, with Microsoft's MFC as an option
// on Windows). CString is a multi-byte string. On Windows the Win32 API is
// the real one; elsewhere posix/win32_posix.h stands in for it. The afx*.h
// headers in this folder include only this file.
#include <algorithm>
#include <cctype>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <type_traits>
#include <utility>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#undef UNICODE
#undef _UNICODE
#include <windows.h>
#include <tchar.h>
#else
#include "posix/win32_posix.h"
#endif

// windows.h's min and max macros, as templates (NOMINMAX keeps the macros
// out of the C++ headers).
template<class A, class B>
constexpr std::common_type_t<A, B> min(A a, B b)
{
	return b < a ? b : a;
}
template<class A, class B>
constexpr std::common_type_t<A, B> max(A a, B b)
{
	return a < b ? b : a;
}

#define TRACE(...) ((void)0)
// MFC's CString, multi-byte.
class CString
{
public:
	CString() = default;
	CString(const char *s) : s_(s ? s : "") {}
	CString(const char *s, int n) : s_(s, s + (std::max)(0, n)) {}
	CString(char c, int n = 1) : s_(static_cast<size_t>((std::max)(0, n)), c) {}
	CString(const std::string &s) : s_(s) {}
	CString(const unsigned char *s) : s_(reinterpret_cast<const char *>(s)) {}

	operator const char *() const { return s_.c_str(); }
	const char *GetString() const { return s_.c_str(); }
	int GetLength() const { return static_cast<int>(std::strlen(s_.c_str())); }
	bool IsEmpty() const { return s_.empty() || !s_[0]; }
	void Empty() { s_.clear(); }
	char GetAt(int i) const { return s_[i]; }
	void SetAt(int i, char c) { s_[i] = c; }
	char operator[](int i) const { return s_[i]; }

	CString &operator=(const char *s)
	{
		s_ = s ? s : "";
		return *this;
	}
	CString &operator=(char c)
	{
		s_.assign(1, c);
		return *this;
	}
	CString &operator+=(const char *s)
	{
		s_ = c() + (s ? s : "");
		return *this;
	}
	CString &operator+=(const CString &s) { return *this += s.s_.c_str(); }
	CString &operator+=(char ch)
	{
		s_ = c() + ch;
		return *this;
	}
	friend CString operator+(const CString &a, const CString &b) { return CString(a.c() + b.c()); }
	friend CString operator+(const CString &a, const char *b) { return CString(a.c() + (b ? b : "")); }
	friend CString operator+(const char *a, const CString &b) { return CString((a ? a : "") + b.c()); }
	friend CString operator+(const CString &a, char b) { return CString(a.c() + b); }
	friend CString operator+(char a, const CString &b) { return CString(a + b.c()); }
	friend bool operator==(const CString &a, const CString &b) { return a.c() == b.c(); }
	friend bool operator==(const CString &a, const char *b) { return a.c() == (b ? b : ""); }
	friend bool operator==(const char *a, const CString &b) { return b == a; }
	friend bool operator!=(const CString &a, const CString &b) { return !(a == b); }
	friend bool operator!=(const CString &a, const char *b) { return !(a == b); }
	friend bool operator!=(const char *a, const CString &b) { return !(b == a); }
	friend bool operator<(const CString &a, const CString &b) { return a.c() < b.c(); }
	friend bool operator>(const CString &a, const CString &b) { return a.c() > b.c(); }

	int Compare(const char *s) const { return std::strcmp(s_.c_str(), s ? s : ""); }
	int CompareNoCase(const char *s) const { return _stricmp(s_.c_str(), s ? s : ""); }
	int Find(const char *sub, int start = 0) const
	{
		const auto text = c();
		if(start < 0 || start > static_cast<int>(text.size())) return -1;
		const auto at = text.find(sub ? sub : "", static_cast<size_t>(start));
		return at == std::string::npos ? -1 : static_cast<int>(at);
	}
	int Find(char ch, int start = 0) const
	{
		const auto text = c();
		if(start < 0 || start > static_cast<int>(text.size())) return -1;
		const auto at = text.find(ch, static_cast<size_t>(start));
		return at == std::string::npos ? -1 : static_cast<int>(at);
	}
	int ReverseFind(char ch) const
	{
		const auto at = c().rfind(ch);
		return at == std::string::npos ? -1 : static_cast<int>(at);
	}
	int FindOneOf(const char *set) const
	{
		const auto at = c().find_first_of(set ? set : "");
		return at == std::string::npos ? -1 : static_cast<int>(at);
	}
	CString Mid(int first) const { return Mid(first, GetLength() - first); }
	CString Mid(int first, int count) const
	{
		const auto text = c();
		first = std::clamp(first, 0, static_cast<int>(text.size()));
		count = std::clamp(count, 0, static_cast<int>(text.size()) - first);
		return CString(text.substr(static_cast<size_t>(first), static_cast<size_t>(count)));
	}
	CString Left(int count) const { return Mid(0, count); }
	CString Right(int count) const
	{
		const int length = GetLength();
		count = std::clamp(count, 0, length);
		return Mid(length - count, count);
	}
	CString SpanExcluding(const char *set) const
	{
		const int at = FindOneOf(set);
		return at < 0 ? *this : Left(at);
	}
	CString &MakeLower()
	{
		for(auto &ch : s_) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
		return *this;
	}
	CString &MakeUpper()
	{
		for(auto &ch : s_) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
		return *this;
	}
	CString &TrimLeft(const char *set = " \t\r\n")
	{
		auto text = c();
		text.erase(0, (std::min)(text.size(), text.find_first_not_of(set)));
		s_ = text;
		return *this;
	}
	CString &TrimLeft(char ch)
	{
		const char set[2] = {ch, 0};
		return TrimLeft(set);
	}
	CString &TrimRight(const char *set = " \t\r\n")
	{
		auto text = c();
		const auto last = text.find_last_not_of(set);
		text.erase(last == std::string::npos ? 0 : last + 1);
		s_ = text;
		return *this;
	}
	CString &TrimRight(char ch)
	{
		const char set[2] = {ch, 0};
		return TrimRight(set);
	}
	CString &Trim() { return TrimLeft().TrimRight(); }
	CString &Trim(const char *set) { return TrimLeft(set).TrimRight(set); }
	CString &Trim(char ch) { return TrimLeft(ch).TrimRight(ch); }
	int Replace(const char *from, const char *to)
	{
		if(!from || !*from) return 0;
		auto text = c();
		const std::string f(from), t(to ? to : "");
		int count = 0;
		for(size_t at = text.find(f); at != std::string::npos; at = text.find(f, at + t.size()), ++count) text.replace(at, f.size(), t);
		s_ = text;
		return count;
	}
	int Replace(char from, char to)
	{
		int count = 0;
		for(auto &ch : s_)
			if(ch == from) ch = to, ++count;
		return count;
	}
	int Remove(char ch)
	{
		auto text = c();
		const auto before = text.size();
		text.erase(std::remove(text.begin(), text.end(), ch), text.end());
		s_ = text;
		return static_cast<int>(before - text.size());
	}
	int Insert(int at, const char *s)
	{
		auto text = c();
		text.insert(std::clamp<size_t>(static_cast<size_t>((std::max)(0, at)), 0, text.size()), s ? s : "");
		s_ = text;
		return GetLength();
	}
	int Delete(int at, int count = 1)
	{
		auto text = c();
		if(at >= 0 && at < static_cast<int>(text.size())) text.erase(static_cast<size_t>(at), static_cast<size_t>((std::max)(0, count)));
		s_ = text;
		return GetLength();
	}
	char *GetBuffer(int minLength = 0)
	{
		const size_t length = std::strlen(s_.c_str());
		s_.resize((std::max)(length, static_cast<size_t>((std::max)(0, minLength))) + 1, '\0');
		return &s_[0];
	}
	char *GetBufferSetLength(int length) { return GetBuffer(length); }
	void ReleaseBuffer(int length = -1)
	{
		if(length < 0)
			s_.resize(std::strlen(s_.c_str()));
		else
			s_.resize(static_cast<size_t>(length));
	}

	template<class... Args>
	void Format(const char *format, Args &&...args)
	{
		s_ = Print(format, Pass(std::forward<Args>(args))...);
	}
	template<class... Args>
	void AppendFormat(const char *format, Args &&...args)
	{
		s_ = c() + Print(format, Pass(std::forward<Args>(args))...);
	}

	// CString arguments to printf-style functions: their characters.
	template<class T>
	static decltype(auto) Pass(T &&value)
	{
		if constexpr(std::is_same_v<std::decay_t<T>, CString>)
			return static_cast<const char *>(value);
		else
			return std::forward<T>(value);
	}

private:
	std::string s_;
	std::string c() const { return std::string(s_.c_str()); }
	static std::string Print(const char *format, ...)
	{
		va_list args;
		va_start(args, format);
		va_list copy;
		va_copy(copy, args);
		const int n = std::vsnprintf(nullptr, 0, format, copy);
		va_end(copy);
		std::string out(n > 0 ? static_cast<size_t>(n) : 0, '\0');
		if(n > 0) std::vsnprintf(&out[0], out.size() + 1, format, args);
		va_end(args);
		return out;
	}
};
typedef CString CStringA;

// The index-th field of full, split at sep; FALSE past the last one.
inline BOOL AfxExtractSubString(CString &out, const char *full, int index, char sep = '\n')
{
	out.Empty();
	if(!full || index < 0)
		return FALSE;
	const char *p = full;
	for(; index > 0; --index)
	{
		p = std::strchr(p, sep);
		if(!p)
			return FALSE;
		++p;
	}
	const char *end = std::strchr(p, sep);
	out = end ? CString(p, static_cast<int>(end - p)) : CString(p);
	return TRUE;
}

// printf-style calls given CStrings (MFC's CString is one pointer, so this
// works there; here the characters are passed).
template<class... Args>
inline int ConvSprintf(char *out, const char *format, Args &&...args)
{
	return (std::sprintf)(out, format, CString::Pass(std::forward<Args>(args))...);
}
template<class... Args>
inline int ConvFprintf(FILE *file, const char *format, Args &&...args)
{
	return (std::fprintf)(file, format, CString::Pass(std::forward<Args>(args))...);
}
template<class... Args>
inline int ConvPrintf(const char *format, Args &&...args)
{
	return (std::printf)(format, CString::Pass(std::forward<Args>(args))...);
}
template<class... Args>
inline int ConvSnprintf(char *out, size_t n, const char *format, Args &&...args)
{
	return (std::snprintf)(out, n, format, CString::Pass(std::forward<Args>(args))...);
}
template<class... Args>
inline int ConvSprintfS(char *out, size_t n, const char *format, Args &&...args)
{
	return (std::snprintf)(out, n, format, CString::Pass(std::forward<Args>(args))...);
}
#define sprintf(...) ConvSprintf(__VA_ARGS__)
#define fprintf(...) ConvFprintf(__VA_ARGS__)
#define printf(...) ConvPrintf(__VA_ARGS__)
#define snprintf(...) ConvSnprintf(__VA_ARGS__)
#define sprintf_s(...) ConvSprintfS(__VA_ARGS__)
#define _snprintf(...) ConvSnprintf(__VA_ARGS__)
