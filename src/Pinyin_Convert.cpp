#include "stdafx.h"
#include "Pinyin_Convert.h"
#include "pinyin_data.inc"
#include <algorithm>
#include <set>
#include <string.h>
#include <ctype.h>

namespace
{
	// Polyphonic abbreviation expansion limits: only characters within the
	// first kAbbrExpandWindow positions are expanded, each polyphonic
	// character contributes at most kMaxInitialsPerChar distinct initials,
	// and no more than kMaxAbbrVariants variants exist at any time.
	const int kAbbrExpandWindow = 64;
	const int kMaxAbbrVariants = 16;
	const int kMaxInitialsPerChar = 2;

	// SegmentQuery caps its split variants; the first four (longest-syllable
	// first) cover practical ambiguity (e.g. "xian" -> xian / xi+an / xia+n).
	const int kMaxQueryVariants = 4;

	// All distinct pinyin syllables, built once from the pinyin table.
	// Readings after '|' are included so "zhongqing" segments as well.
	const std::set<std::string>& GetSyllables()
	{
		static const std::set<std::string> syllables = []()
		{
			std::set<std::string> s;
			for (int i = 0; i < kPinyinTableSize; i++)
			{
				const char* p = kPinyinTable[i].py;
				while (*p != '\0')
				{
					const char* bar = strchr(p, '|');
					// Skip empty readings (e.g. a stray '|' in data): an
					// empty syllable would make DfsSegment recurse without
					// advancing pos.
					if (bar != p)
						s.insert(std::string(p, bar != NULL ? bar - p : strlen(p)));
					p = bar != NULL ? bar + 1 : p + strlen(p);
				}
			}
			return s;
		}();
		return syllables;
	}

	// True when q is a (strict or exact) prefix of some pinyin syllable.
	bool PrefixOfSyllable(const std::string& q)
	{
		const std::set<std::string>& s = GetSyllables();
		std::set<std::string>::const_iterator it = s.lower_bound(q);
		if (it != s.end() && it->compare(0, q.size(), q) == 0)
			return true;
		return false;
	}

	// Emits segmentation cores: " s1 s2 tail" (boundary space before the
	// first segment). Option A stops with the whole remaining suffix as
	// tail; Option B consumes one complete syllable and continues, longest
	// first, so the greedy split wins the variant budget.
	void DfsSegment(const std::string& query, int pos,
		std::vector<std::string>& parts, std::vector<std::string>& out)
	{
		if (out.size() >= (size_t)kMaxQueryVariants)
			return;

		std::string rest = query.substr(pos);
		if (rest.empty() || PrefixOfSyllable(rest))
		{
			std::string core = "";
			for (size_t i = 0; i < parts.size(); i++)
			{
				core += " ";
				core += parts[i];
			}
			if (!rest.empty())
			{
				core += " ";
				core += rest;
			}
			out.push_back(core);
		}
		if (rest.empty())
			return;

		std::vector<std::string> cands;
		for (std::set<std::string>::const_iterator it = GetSyllables().begin();
			it != GetSyllables().end(); ++it)
		{
			if (rest.size() >= it->size() && rest.compare(0, it->size(), *it) == 0)
				cands.push_back(*it);
		}
		std::sort(cands.begin(), cands.end(),
			[](const std::string& a, const std::string& b)
		{
			return a.size() > b.size();
		});
		for (size_t i = 0; i < cands.size(); i++)
		{
			// c == rest is already emitted by option A above.
			if (cands[i] != rest)
			{
				parts.push_back(cands[i]);
				DfsSegment(query, pos + (int)cands[i].size(), parts, out);
				parts.pop_back();
			}
			if (out.size() >= (size_t)kMaxQueryVariants)
				return;
		}
	}
}

CString CPinyinConvert::ExtractAlpha(const CString& input)
{
	CString result;
	for (int i = 0; i < input.GetLength(); i++)
	{
		TCHAR c = input[i];
		if ((c >= _T('a') && c <= _T('z')) || (c >= _T('A') && c <= _T('Z')))
			result += c;
	}
	return result;
}

const char* CPinyinConvert::LookupPinyin(wchar_t ch)
{
	if (ch < kPinyinTableFirst || ch > kPinyinTableLast)
		return NULL;

	int lo = 0;
	int hi = kPinyinTableSize - 1;
	while (lo <= hi)
	{
		int mid = (lo + hi) / 2;
		if (kPinyinTable[mid].ch == ch)
			return kPinyinTable[mid].py;
		else if (kPinyinTable[mid].ch < ch)
			lo = mid + 1;
		else
			hi = mid - 1;
	}
	return NULL;
}

PinyinStreams CPinyinConvert::BuildStreams(const CString& text, int maxChars)
{
	PinyinStreams out;
	int n = text.GetLength();
	if (n > maxChars)
		n = maxChars;

	// --- Segments: one per CJK character (preferred reading) and one per
	// run of consecutive ASCII letters (lowercased word block). ---
	struct Seg
	{
		std::string value;
		int owner;
	};
	std::vector<Seg> segs;
	std::string asciiBlock;
	int asciiOwner = -1;

	auto flushAscii = [&]()
	{
		if (!asciiBlock.empty())
		{
			segs.push_back(Seg{asciiBlock, asciiOwner});
			asciiBlock.clear();
			asciiOwner = -1;
		}
	};

	// --- Abbreviation variants (semantics unchanged from the legacy
	// one-letter-per-character stream, polyphonic expansion included). ---
	out.abbrVariants.emplace_back();
	out.abbrVariants[0].charLens.assign(n, 0);

	for (int i = 0; i < n; i++)
	{
		wchar_t ch = text[i];
		const char* py = LookupPinyin(ch);
		if (py != NULL && py[0] != '\0')
		{
			flushAscii();
			segs.push_back(Seg{std::string(py, strchr(py, '|') ? (int)(strchr(py, '|') - py) : (int)strlen(py)), i});

			// Distinct initials of the readings, capped at two.
			char initials[kMaxInitialsPerChar];
			int initialCount = 0;
			const char* p = py;
			while (*p != '\0' && initialCount < kMaxInitialsPerChar)
			{
				char c = (char)tolower((unsigned char)*p);
				bool dup = false;
				for (int k = 0; k < initialCount; k++)
				{
					if (initials[k] == c)
					{
						dup = true;
						break;
					}
				}
				if (!dup)
					initials[initialCount++] = c;
				p = strchr(p, '|');
				if (p == NULL)
					break;
				p++;
			}

			for (size_t v = 0; v < out.abbrVariants.size(); v++)
			{
				out.abbrVariants[v].stream += initials[0];
				out.abbrVariants[v].charLens[i] = 1;
			}

			// Expand polyphonic characters into extra abbreviation variants.
			if (initialCount > 1 && i < kAbbrExpandWindow &&
				(int)out.abbrVariants.size() < kMaxAbbrVariants)
			{
				int room = kMaxAbbrVariants - (int)out.abbrVariants.size();
				int toAdd = min(room, (int)out.abbrVariants.size());
				int base = (int)out.abbrVariants.size();
				for (int j = 0; j < toAdd; j++)
					out.abbrVariants.push_back(out.abbrVariants[j]);
				for (int j = 0; j < toAdd; j++)
				{
					PinyinStreams::AbbrVariant& nv = out.abbrVariants[base + j];
					// The copied variant ends with initials[0] for this char;
					// swap it to the alternate reading's initial.
					nv.stream[nv.stream.size() - 1] = initials[1];
					nv.charLens[i] = 1;
				}
			}
		}
		else if ((ch >= L'a' && ch <= L'z') || (ch >= L'A' && ch <= L'Z'))
		{
			char lc = (ch >= L'A' && ch <= L'Z') ? (char)(ch - L'A' + L'a') : (char)ch;
			if (asciiOwner == -1)
			{
				asciiOwner = i;
				asciiBlock.clear();
			}
			asciiBlock += lc;
			for (size_t v = 0; v < out.abbrVariants.size(); v++)
			{
				out.abbrVariants[v].stream += lc;
				out.abbrVariants[v].charLens[i] = 1;
			}
		}
		else
		{
			flushAscii();
		}
	}
	flushAscii();

	// --- Render the space-separated pinyin stream. The boundary space in
	// front of each segment (and the leading/trailing spaces at the stream
	// ends) are charged to the owning character so that
	// sum(pinyinCharLens) == pinyin.size() and byte offsets map back to
	// input characters exactly. A match anchored at a segment start then
	// highlights exactly the characters of the matched syllables. ---
	out.pinyinCharLens.assign(n, 0);
	out.pinyin.reserve(segs.size() * 6 + 4);
	for (size_t j = 0; j < segs.size(); j++)
	{
		int owner = segs[j].owner;
		int extra = 1; // boundary space before this segment
		if (j + 1 == segs.size())
			extra += 1; // trailing space at the end of the stream
		out.pinyinCharLens[owner] = (int)segs[j].value.size() + extra;
		if (j == 0)
			out.pinyin += ' ';
		out.pinyin += segs[j].value;
		out.pinyin += ' ';
	}

	return out;
}

std::pair<CString, CString> CPinyinConvert::TextToPinyin(const CString& text)
{
	PinyinStreams streams = BuildStreams(text);
	std::string abbr = streams.AbbrColumn();
	return std::make_pair(CString(CA2T(streams.pinyin.c_str(), CP_UTF8)),
		CString(CA2T(abbr.c_str(), CP_UTF8)));
}

PinyinQuery CPinyinConvert::SegmentQuery(const std::string& query)
{
	PinyinQuery q;
	if (query.empty())
		return q;

	std::vector<std::string> parts;
	std::vector<std::string> cores;
	DfsSegment(query, 0, parts, cores);
	if (cores.empty())
		return q;

	q.bAnchored = true;
	q.patterns.reserve(cores.size());
	for (size_t i = 0; i < cores.size(); i++)
	{
		// "%<core>%" matches the boundary-anchored region; the leading %
		// absorbs any preceding text including the boundary space.
		std::string p = "%";
		p += cores[i];
		p += "%";
		q.patterns.push_back(p);
	}
	return q;
}

size_t CPinyinConvert::FindAnchoredInStream(const std::string& stream, const std::string& query, size_t* matchLen)
{
	if (matchLen != NULL)
		*matchLen = 0;

	PinyinQuery q = SegmentQuery(query);
	if (!q.bAnchored)
		return std::string::npos;

	size_t best = std::string::npos;
	for (size_t i = 0; i < q.patterns.size(); i++)
	{
		// Pattern is "%<core>%"; strip the leading '%' to locate the core.
		std::string core = q.patterns[i].substr(1, q.patterns[i].size() - 2);
		size_t pos = stream.find(core);
		if (pos != std::string::npos && pos < best)
		{
			best = pos;
			if (matchLen != NULL)
				*matchLen = core.size();
		}
	}
	return best;
}
