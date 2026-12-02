#pragma once
#include <string>
#include <vector>
#include <utility>
#include <afx.h>

// Single source of truth for pinyin index streams. The database columns
// (pinyin / pinyinAbbr) and the list highlight offsets are both derived from
// this structure so they can never drift apart.
//
// Stream format v2: the full-pinyin stream is syllable/word-separated with a
// leading and a trailing space (" zhang san "), so every syllable sits
// between two space boundaries and the boundary-anchored SQL pattern
// "'% zhang s%'" matches at both the start of the stream and mid-stream in
// one predicate. Abbr variant streams get a trailing space per variant so
// anchored matching works for the last variant too. Each space byte is
// charged to the char that produced it in the char length tables, keeping
// sum(charLens) == stream.size() so highlight offsets stay exact.
struct PinyinStreams
{
	// Full pinyin stream: preferred (first) reading of each character,
	// lowercase, space-separated syllables; a run of letters/digits forms
	// one word block. Empty for text without pinyin-able characters.
	std::string pinyin;
	// For each input character: how many stream bytes it contributes. The
	// boundary space in front of its syllable/block belongs to it, and the
	// final character also owns the trailing space, so
	// sum(charLens) == pinyin.size().
	std::vector<int> pinyinCharLens;

	// Abbreviation variant: first letter of each character's reading.
	// Variant 0 uses the preferred reading; polyphonic characters expand into
	// additional variants so e.g. "重庆" can also be found by "cq".
	// Each variant stream is followed by a single space when at least one
	// variant is present.
	struct AbbrVariant
	{
		std::string stream;
		std::vector<int> charLens;
	};
	std::vector<AbbrVariant> abbrVariants;

	// Column value for pinyinAbbr: " v1 v2 " - a leading space plus every
	// variant stream with a trailing space, so an anchored pattern like
	// LIKE '% zq %' finds an exact variant at any position in the column.
	std::string AbbrColumn() const
	{
		std::string result;
		bool any = false;
		for (size_t i = 0; i < abbrVariants.size(); i++)
		{
			if (!abbrVariants[i].stream.empty())
				any = true;
			result += abbrVariants[i].stream;
			result += ' ';
		}
		return any ? (" " + result) : std::string();
	}
};

// Segmented pinyin query: leading syllable boundaries are encoded in the
// patterns so " zhang" matches only at a syllable start; a non-empty tail
// means the query ends mid-syllable, so the pattern has no trailing space.
struct PinyinQuery
{
	// True when segmentation produced a syllable-anchored pattern.
	bool bAnchored = false;
	// LIKE patterns to OR together, e.g. "% zhang s%" (<=4 variants).
	std::vector<std::string> patterns;
};

class CPinyinConvert
{
public:
	// Builds the pinyin streams for text (only the first maxChars characters).
	static PinyinStreams BuildStreams(const CString& text, int maxChars = 2000);

	// Returns (pinyin column value, pinyinAbbr column value).
	static std::pair<CString, CString> TextToPinyin(const CString& text);

	static CString ExtractAlpha(const CString& input);

	// Splits a lowercase, letters-only query into syllable segments so its
	// letters align to syllable boundaries: "zhangs" -> "% zhang s%",
	// "zhangsan" -> "% zhang san%" (a pattern carries no trailing space).
	// Backtracks all splits, capped at 4 variants ("xian" -> xian / xia+n /
	// xi+an / ...). When no split aligns to a syllable (e.g. "hello"), no
	// pattern is produced: the caller falls back to abbreviation matching
	// only.
	static PinyinQuery SegmentQuery(const std::string& query);

	// In-memory stream search used by the list highlighter; mirrors the
	// SegmentQuery boundary semantics on a space-separated stream. Returns
	// the byte position where the matched region begins (the boundary
	// space) or npos; matchLen receives the number of stream bytes covered
	// by the matched region including separator spaces.
	static size_t FindAnchoredInStream(const std::string& stream,
		const std::string& query, size_t* matchLen = NULL);

private:
	static const char* LookupPinyin(wchar_t ch);
};
