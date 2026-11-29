//============================================================================
// frontend_history.cpp - year, maker and description from MAME's history.xml.
// See frontend_history.h. Standard C++ only, so it is unit tested on its own
// (tests/test_frontend_history.cpp).
//============================================================================

#include "frontend_history.h"

#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>

namespace {

	std::mutex                                       s_mutex;
	std::unordered_map<std::string, fehist::Entry>   s_entries;   // filled once, then read-only
	std::atomic<bool>                                s_ready{ false };
	std::thread                                      s_thread;
	std::string                                      s_startedPath;

	// Homebrew drivers that history.xml does not know. They are clones of a
	// commercial game, so without an entry here the menu would show the
	// parent's text.
	struct BuiltIn { const char* name; fehist::Entry entry; };
	const BuiltIn kBuiltIn[] = {
		{ "galkon",   { "2024", "Jeff Mathews",
			"Galkon is a new homebrew game by Jeff Mathews, written for the Sega G-80 color vector hardware." } },
		{ "atvector", { "2024", "Jeff Mathews",
			"Attack Vektor is a new homebrew game by Jeff Mathews, written for the Sega G-80 color vector hardware." } },
	};

	// &apos; &quot; &amp; &lt; &gt; -> the character. Anything else is left.
	std::string decode_entities(const std::string& in)
	{
		static const struct { const char* ent; char ch; } kEnt[] = {
			{ "&apos;", '\'' }, { "&quot;", '"' }, { "&amp;", '&' }, { "&lt;", '<' }, { "&gt;", '>' } };

		std::string out;
		out.reserve(in.size());
		for (size_t i = 0; i < in.size(); )
		{
			if (in[i] == '&')
			{
				bool hit = false;
				for (const auto& e : kEnt)
				{
					const size_t n = std::char_traits<char>::length(e.ent);
					if (in.compare(i, n, e.ent) == 0) { out += e.ch; i += n; hit = true; break; }
				}
				if (hit) continue;
			}
			out += in[i++];
		}
		return out;
	}

	// Keep what the vector font can draw: printable ASCII. Typographic quotes
	// and dashes (multi-byte in UTF-8) become their plain forms; other
	// non-ASCII text (Japanese titles, accents) is dropped.
	std::string to_ascii(const std::string& in)
	{
		std::string out;
		out.reserve(in.size());
		for (size_t i = 0; i < in.size(); ++i)
		{
			const unsigned char c = (unsigned char)in[i];
			if ((c >= 32 && c < 127) || c == '\n') { out += (char)c; continue; }   // line breaks carry the structure
			if (c == '\t') { out += ' '; continue; }
			// U+2018/2019 quotes, U+201C/201D double quotes, U+2013/2014 dashes
			if (c == 0xE2 && i + 2 < in.size() && (unsigned char)in[i + 1] == 0x80)
			{
				const unsigned char d = (unsigned char)in[i + 2];
				if (d == 0x98 || d == 0x99) out += '\'';
				else if (d == 0x9C || d == 0x9D) out += '"';
				else if (d == 0x93 || d == 0x94) out += '-';
				i += 2;
			}
		}
		return out;
	}

	std::string trim(const std::string& s)
	{
		size_t a = 0, b = s.size();
		while (a < b && std::isspace((unsigned char)s[a])) ++a;
		while (b > a && std::isspace((unsigned char)s[b - 1])) --b;
		return s.substr(a, b - a);
	}

	// "- TECHNICAL -", "- CAST OF CHARACTERS -": a section heading.
	bool is_section_heading(const std::string& line)
	{
		return line.size() >= 5 && line[0] == '-' && line[1] == ' ' &&
			line[line.size() - 1] == '-' && line[line.size() - 2] == ' ';
	}

	std::vector<std::string> split_lines(const std::string& s)
	{
		std::vector<std::string> lines;
		size_t start = 0;
		while (start <= s.size())
		{
			size_t nl = s.find('\n', start);
			if (nl == std::string::npos) nl = s.size();
			std::string line = s.substr(start, nl - start);
			if (!line.empty() && line.back() == '\r') line.pop_back();
			lines.push_back(trim(line));
			start = nl + 1;
		}
		return lines;
	}

	void worker(std::string path, std::vector<std::string> wanted)
	{
		std::string xml;
		FILE* f = nullptr;
#ifdef _WIN32
		fopen_s(&f, path.c_str(), "rb");
#else
		f = std::fopen(path.c_str(), "rb");
#endif
		if (f)
		{
			std::fseek(f, 0, SEEK_END);
			const long size = std::ftell(f);
			std::fseek(f, 0, SEEK_SET);
			if (size > 0)
			{
				xml.resize((size_t)size);
				const size_t got = std::fread(&xml[0], 1, (size_t)size, f);
				xml.resize(got);
			}
			std::fclose(f);
		}

		std::vector<std::pair<std::string, fehist::Entry>> found;
		if (!xml.empty()) found = fehist::scan(xml, wanted);

		{
			std::lock_guard<std::mutex> lk(s_mutex);
			for (auto& kv : found) s_entries.emplace(std::move(kv.first), std::move(kv.second));
		}
		s_ready.store(true);
	}

}  // namespace

namespace fehist {

	Entry parse_text(const std::string& xmlText, size_t maxBlurb)
	{
		Entry e;
		const std::vector<std::string> lines = split_lines(to_ascii(decode_entities(xmlText)));

		// The "Title (c) YEAR Maker." line.
		size_t at = lines.size();
		for (size_t i = 0; i < lines.size(); ++i)
		{
			const size_t c = lines[i].find(" (c) ");
			if (c == std::string::npos) continue;

			std::string rest = trim(lines[i].substr(c + 5));     // "1979 Atari, Incorporated."
			const size_t sp = rest.find(' ');
			e.year = (sp == std::string::npos) ? rest : rest.substr(0, sp);
			e.maker = (sp == std::string::npos) ? std::string() : trim(rest.substr(sp + 1));
			while (!e.maker.empty() && e.maker.back() == '.') e.maker.pop_back();
			// A "year" that is not one ("Unknown") belongs to the maker.
			if (!e.year.empty() && !std::isdigit((unsigned char)e.year[0]))
			{
				e.maker = trim(e.year + " " + e.maker);
				e.year.clear();
			}
			at = i + 1;
			break;
		}
		if (at >= lines.size()) return e;

		// The first paragraph after it, stopping at a blank line or a section.
		std::string para;
		for (size_t i = at; i < lines.size(); ++i)
		{
			const std::string& ln = lines[i];
			if (ln.empty()) { if (!para.empty()) break; continue; }
			if (is_section_heading(ln)) break;
			if (!para.empty()) para += ' ';
			para += ln;
		}

		if (para.size() > maxBlurb && maxBlurb > 8)
		{
			size_t cut = para.rfind(' ', maxBlurb - 3);
			if (cut == std::string::npos || cut < maxBlurb / 2) cut = maxBlurb - 3;
			para = trim(para.substr(0, cut)) + "...";
		}
		e.blurb = para;
		return e;
	}

	std::vector<std::pair<std::string, Entry>>
		scan(const std::string& xml, const std::vector<std::string>& wanted)
	{
		std::vector<std::pair<std::string, Entry>> out;
		const std::unordered_set<std::string> want(wanted.begin(), wanted.end());
		if (want.empty()) return out;

		static const char kOpen[] = "<entry>", kClose[] = "</entry>";
		static const char kSys[] = "<system name=\"";

		size_t pos = 0;
		while (true)
		{
			const size_t b = xml.find(kOpen, pos);
			if (b == std::string::npos) break;
			const size_t e = xml.find(kClose, b);
			if (e == std::string::npos) break;
			pos = e + sizeof(kClose) - 1;

			// Arcade machines are listed under <systems>; everything else in
			// the file is home software (<software>), which is most of it.
			const size_t sysBlock = xml.find("<systems>", b);
			if (sysBlock == std::string::npos || sysBlock > e) continue;

			std::vector<std::string> hits;
			size_t s = sysBlock;
			while (true)
			{
				s = xml.find(kSys, s);
				if (s == std::string::npos || s > e) break;
				s += sizeof(kSys) - 1;
				const size_t q = xml.find('"', s);
				if (q == std::string::npos || q > e) break;
				std::string name = xml.substr(s, q - s);
				if (want.count(name)) hits.push_back(std::move(name));
				s = q;
			}
			if (hits.empty()) continue;

			const size_t t0 = xml.find("<text>", b);
			if (t0 == std::string::npos || t0 > e) continue;
			const size_t t1 = xml.find("</text>", t0);
			if (t1 == std::string::npos || t1 > e) continue;

			const Entry entry = parse_text(xml.substr(t0 + 6, t1 - (t0 + 6)));
			for (std::string& name : hits)
				out.emplace_back(std::move(name), entry);
		}
		return out;
	}

	void load_async(const char* path, const std::vector<std::string>& wanted)
	{
		if (!path || !path[0] || wanted.empty()) return;
		if (s_startedPath == path) return;         // already loading or loaded
		if (s_thread.joinable()) s_thread.join();

		s_startedPath = path;
		s_ready.store(false);
		s_thread = std::thread(worker, std::string(path), wanted);
	}

	const Entry* find(const char* driverName, const char* parentName)
	{
		if (!s_ready.load() || !driverName) return nullptr;

		std::lock_guard<std::mutex> lk(s_mutex);
		// 1. the driver's own history.xml entry
		auto it = s_entries.find(driverName);
		if (it != s_entries.end()) return &it->second;     // nothing is added once ready, so the address stays good
		// 2. a built-in entry for the driver (static storage)
		for (const BuiltIn& b : kBuiltIn)
			if (std::strcmp(b.name, driverName) == 0) return &b.entry;
		// 3. the parent's history.xml entry
		if (parentName && parentName[0])
		{
			it = s_entries.find(parentName);
			if (it != s_entries.end()) return &it->second;
		}
		return nullptr;
	}

	bool ready() { return s_ready.load(); }

	void wait()
	{
		if (s_thread.joinable()) s_thread.join();
	}

}  // namespace fehist
