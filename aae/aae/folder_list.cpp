// -----------------------------------------------------------------------------
// This file is part of the AAE (Another Arcade Emulator) project.
//
// Copyright (C) 2025-2026 Tim Cottrill
//
// This code is released under the GNU General Public License v3.0
// or (at your option) any later version. See the accompanying
// source files and license text for full details.
// -----------------------------------------------------------------------------

#include "folder_list.h"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <system_error>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace fs = std::filesystem;

namespace flist
{
	namespace
	{
		const int kZipCap = 9999;

		char lower_ascii(char c)
		{
			return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
		}

		std::string lower(const std::string& s)
		{
			std::string r = s;
			for (char& c : r) c = lower_ascii(c);
			return r;
		}

		// Absolute, lexically normalized, preferred separators, no trailing
		// separator except for a root such as "C:\" or "/".
		std::string normalize(const std::string& path)
		{
			try {
				std::error_code ec;
				fs::path p(path);
				fs::path a = fs::absolute(p, ec);
				if (!ec) p = a;
				p = p.lexically_normal();
				p.make_preferred();
				std::string s = p.string();
				bool isRoot = (p == p.root_path());
				while (!isRoot && s.size() > 1 && (s.back() == '\\' || s.back() == '/')) {
					s.pop_back();
					isRoot = (fs::path(s) == fs::path(s).root_path());
				}
				return s;
			}
			catch (...) {
				return std::string();
			}
		}

#ifdef _WIN32
		// Keeps "no disk in the drive" dialogs from appearing while probing.
		struct ErrorModeGuard
		{
			UINT old;
			ErrorModeGuard() : old(SetErrorMode(SEM_FAILCRITICALERRORS)) {}
			~ErrorModeGuard() { SetErrorMode(old); }
		};
#endif

		bool is_dir(const fs::path& p)
		{
			std::error_code ec;
			bool d = fs::is_directory(p, ec);
			return d && !ec;
		}

#ifndef _WIN32
		void add_unique(std::vector<std::string>& v, const std::string& s)
		{
			if (std::find(v.begin(), v.end(), s) == v.end()) v.push_back(s);
		}

		void add_children(std::vector<std::string>& v, const fs::path& dir)
		{
			std::error_code ec;
			fs::directory_iterator it(dir, ec), end;
			if (ec) return;
			std::vector<std::string> found;
			while (it != end) {
				std::error_code e2;
				if (it->is_directory(e2) && !e2) found.push_back(it->path().string());
				it.increment(e2);
				if (e2) break;
			}
			std::sort(found.begin(), found.end());
			for (const auto& f : found) add_unique(v, f);
		}
#endif
	}

	std::vector<std::string> roots()
	{
		std::vector<std::string> out;
		try {
#ifdef _WIN32
			ErrorModeGuard guard;
			DWORD mask = GetLogicalDrives();
			for (int i = 0; i < 26; ++i) {
				if (mask & (1u << i)) {
					std::string r;
					r += (char)('A' + i);
					r += ":\\";
					out.push_back(r);
				}
			}
#else
			out.push_back("/");
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4996)
#endif
			const char* home = std::getenv("HOME");
#ifdef _MSC_VER
#pragma warning(pop)
#endif
			if (home && home[0]) {
				std::error_code ec;
				if (fs::is_directory(fs::path(home), ec) && !ec) add_unique(out, home);
			}
			// /run/media/<user>/<volume>
			{
				std::error_code ec;
				fs::directory_iterator it("/run/media", ec), end;
				if (!ec) {
					std::vector<std::string> users;
					while (it != end) {
						std::error_code e2;
						if (it->is_directory(e2) && !e2) users.push_back(it->path().string());
						it.increment(e2);
						if (e2) break;
					}
					std::sort(users.begin(), users.end());
					for (const auto& u : users) add_children(out, u);
				}
			}
			add_children(out, "/media");
#endif
		}
		catch (...) {
		}
		return out;
	}

	Listing list(const std::string& path)
	{
		Listing res;
		if (path.empty()) {
			res.dirs = roots();
			return res;
		}
		try {
#ifdef _WIN32
			ErrorModeGuard guard;
#endif
			std::string norm = normalize(path);
			fs::path p(norm);
			std::error_code ec;
			fs::directory_iterator it(p, ec), end;
			if (norm.empty() || ec || !is_dir(p)) {
				res.ok = false;
				res.path.clear();
				res.dirs = roots();
				return res;
			}
			res.path = norm;
			while (it != end) {
				std::error_code e2;
				const fs::directory_entry& de = *it;
				// A name the narrow character set cannot hold makes string()
				// throw on Windows. Such an entry is left out (the loaders
				// could not open it either) instead of losing the whole folder.
				std::string name;
				try { name = de.path().filename().string(); }
				catch (...) { name.clear(); }
				if (!name.empty() && name[0] != '.') {
					bool d = de.is_directory(e2);
					if (!e2) {
						if (d) {
							bool skip = false;
#ifdef _WIN32
							DWORD attr = GetFileAttributesW(de.path().c_str());
							if (attr != INVALID_FILE_ATTRIBUTES &&
								(attr & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)))
								skip = true;
#endif
							if (!skip) res.dirs.push_back(name);
						}
						else if (res.zipCount < kZipCap) {
							std::error_code e3;
							if (de.is_regular_file(e3) && !e3 &&
								lower(de.path().extension().string()) == ".zip")
								++res.zipCount;
						}
					}
				}
				std::error_code e4;
				it.increment(e4);
				if (e4) break;
			}
			std::sort(res.dirs.begin(), res.dirs.end(),
				[](const std::string& a, const std::string& b) {
					std::string la = lower(a), lb = lower(b);
					if (la != lb) return la < lb;
					return a < b;
				});
		}
		catch (...) {
			res.ok = false;
			res.path.clear();
			res.zipCount = 0;
			res.dirs = roots();
		}
		return res;
	}

	std::string parent(const std::string& path)
	{
		if (path.empty()) return std::string();
		try {
			std::string norm = normalize(path);
			if (norm.empty()) return std::string();
			fs::path p(norm);
			if (p == p.root_path()) return std::string();
			std::string par = p.parent_path().string();
			return normalize(par);
		}
		catch (...) {
			return std::string();
		}
	}

	bool usable(const std::string& path)
	{
		if (path.empty()) return false;
		try {
			fs::path p(path);
			if (p.string() != path) return false;
			return is_dir(p);
		}
		catch (...) {
			return false;
		}
	}

	std::string printable(const std::string& name)
	{
		std::string r;
		r.reserve(name.size());
		for (char ch : name) {
			unsigned char c = (unsigned char)ch;
			if (c >= 'a' && c <= 'z') c = (unsigned char)(c - 'a' + 'A');
			if (c < 0x20 || c > 0x7E) c = '?';
			r += (char)c;
		}
		return r;
	}

	std::string fit_left(const std::string& s, size_t maxChars)
	{
		if (s.size() <= maxChars) return s;
		if (maxChars <= 3) return std::string(maxChars, '.');
		return "..." + s.substr(s.size() - (maxChars - 3));
	}

	std::string fit_right(const std::string& s, size_t maxChars)
	{
		if (s.size() <= maxChars) return s;
		if (maxChars <= 3) return std::string(maxChars, '.');
		return s.substr(0, maxChars - 3) + "...";
	}
}
