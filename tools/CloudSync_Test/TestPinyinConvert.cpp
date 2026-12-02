#include <gtest/gtest.h>
#include "../../src/Pinyin_Convert.h"

TEST(PinyinConvert, ExtractAlphaPureLetters)
{
	CPinyinConvert conv;
	EXPECT_TRUE(conv.ExtractAlpha(_T("nihao")) == _T("nihao"));
}

TEST(PinyinConvert, ExtractAlphaMixedCase)
{
	CPinyinConvert conv;
	EXPECT_TRUE(conv.ExtractAlpha(_T("NiHao")) == _T("NiHao"));
}

TEST(PinyinConvert, ExtractAlphaRemovesSpace)
{
	CPinyinConvert conv;
	EXPECT_TRUE(conv.ExtractAlpha(_T("ni hao")) == _T("nihao"));
}

TEST(PinyinConvert, ExtractAlphaKeepsOnlyLettersWithChinese)
{
	CPinyinConvert conv;
	EXPECT_TRUE(conv.ExtractAlpha(_T("ni好")) == _T("ni"));
}

TEST(PinyinConvert, ExtractAlphaDigitsReturnEmpty)
{
	CPinyinConvert conv;
	EXPECT_TRUE(conv.ExtractAlpha(_T("123")) == _T(""));
}

TEST(PinyinConvert, ExtractAlphaEmptyInput)
{
	CPinyinConvert conv;
	EXPECT_TRUE(conv.ExtractAlpha(_T("")) == _T(""));
}

TEST(PinyinConvert, TextToPinyinChinese)
{
	auto py = CPinyinConvert::TextToPinyin(_T("你好"));
	EXPECT_TRUE(py.first.GetLength() > 0);
	EXPECT_TRUE(py.second.GetLength() > 0);
}

TEST(PinyinConvert, TextToPinyinMixed)
{
	auto py = CPinyinConvert::TextToPinyin(_T("hello世界"));
	EXPECT_TRUE(py.first.GetLength() > 0);
	EXPECT_TRUE(py.second.GetLength() > 0);
}

TEST(PinyinConvert, TextToPinyinEmpty)
{
	auto py = CPinyinConvert::TextToPinyin(_T(""));
	EXPECT_TRUE(py.first.IsEmpty());
	EXPECT_TRUE(py.second.IsEmpty());
}

// ---------------------------------------------------------------------------
// Stream format v2
// ---------------------------------------------------------------------------

TEST(PinyinStreamsV2, CJKSpaceSeparated)
{
	PinyinStreams s = CPinyinConvert::BuildStreams(_T("你好"));
	EXPECT_EQ(s.pinyin, " ni hao ");
	// 你 owns the leading space + "ni"; 好 owns the boundary space + "hao"
	// + the trailing space.
	EXPECT_EQ(s.pinyinCharLens[0], 3);
	EXPECT_EQ(s.pinyinCharLens[1], 5);
}

TEST(PinyinStreamsV2, CharLensSumMatchesStreamSize)
{
	const TCHAR* texts[] = { _T("你好"), _T("张三"), _T("hello"),
		_T("hello世界"), _T("重庆"), _T("123!!!"), _T(""), _T("a b") };
	for (const TCHAR* t : texts)
	{
		PinyinStreams s = CPinyinConvert::BuildStreams(t);
		size_t sum = 0;
		for (size_t i = 0; i < s.pinyinCharLens.size(); i++)
			sum += (size_t)s.pinyinCharLens[i];
		EXPECT_EQ(sum, s.pinyin.size()) << t;
	}
}

TEST(PinyinStreamsV2, EnglishWordBlock)
{
	PinyinStreams s = CPinyinConvert::BuildStreams(_T("hello"));
	EXPECT_EQ(s.pinyin, " hello ");
	// The whole block (5 letters + leading + trailing space) is charged to
	// the first character.
	EXPECT_EQ(s.pinyinCharLens[0], 7);
	EXPECT_EQ(s.pinyinCharLens[1], 0);
}

TEST(PinyinStreamsV2, MixedEnglishAndChineseBlocks)
{
	PinyinStreams s = CPinyinConvert::BuildStreams(_T("A b你好"));
	// "a" and "b" are separate blocks (separated by a space).
	EXPECT_EQ(s.pinyin, " a b ni hao ");
	EXPECT_EQ(s.pinyinCharLens[0], 2); // " a"
	EXPECT_EQ(s.pinyinCharLens[2], 2); // " b"
}

TEST(PinyinStreamsV2, NoPinyinCharsYieldsEmptyStreams)
{
	PinyinStreams s = CPinyinConvert::BuildStreams(_T("123!!!"));
	EXPECT_TRUE(s.pinyin.empty());
	EXPECT_TRUE(s.AbbrColumn().empty());
}

TEST(PinyinStreamsV2, AbbrColumnTrailingSpacePerVariant)
{
	PinyinStreams s = CPinyinConvert::BuildStreams(_T("张三"));
	EXPECT_EQ(s.AbbrColumn(), " zs ");
}

TEST(PinyinStreamsV2, PolyphonicAbbrVariants)
{
	// 重 = zhong|chong|tong -> preferred initial "z", variant "zq"; the
	// polyphonic expansion adds "cq". Each variant is space bounded so an
	// anchored "% zq %" matches the exact variant at any position.
	PinyinStreams s = CPinyinConvert::BuildStreams(_T("重庆"));
	EXPECT_EQ(s.abbrVariants.size(), 2u);
	EXPECT_EQ(s.abbrVariants[0].stream, "zq");
	EXPECT_EQ(s.abbrVariants[1].stream, "cq");
	EXPECT_EQ(s.AbbrColumn(), " zq cq ");
}

// ---------------------------------------------------------------------------
// SegmentQuery: syllable-boundary splitting
// ---------------------------------------------------------------------------

TEST(SegmentQuery, CompleteSyllables)
{
	PinyinQuery q = CPinyinConvert::SegmentQuery("zhangsan");
	EXPECT_TRUE(q.bAnchored);
	// The greedy split wins the first pattern; backtracked splits fill out
	// the rest within the 4-variant cap, including "ng" and "n" being
	// valid syllables on their own ("zha" + "ng" + "san", ...).
	EXPECT_EQ(q.patterns[0], "% zhang san%");
	EXPECT_EQ(q.patterns[1], "% zhang sa n%");
	EXPECT_EQ(q.patterns.size(), 4u);
}

TEST(SegmentQuery, PartialTail)
{
	PinyinQuery q = CPinyinConvert::SegmentQuery("zhangs");
	EXPECT_TRUE(q.bAnchored);
	EXPECT_EQ(q.patterns[0], "% zhang s%");
}

TEST(SegmentQuery, SingleSyllable)
{
	PinyinQuery q = CPinyinConvert::SegmentQuery("an");
	EXPECT_TRUE(q.bAnchored);
	EXPECT_EQ(q.patterns[0], "% an%");
}

TEST(SegmentQuery, AmbiguityVariantsCapped)
{
	// "xian" splits as xian / xi+an / xia+n: at most kMaxQueryVariants cores.
	PinyinQuery q = CPinyinConvert::SegmentQuery("xian");
	EXPECT_TRUE(q.bAnchored);
	EXPECT_LE(q.patterns.size(), 4u);
	EXPECT_GE(q.patterns.size(), 2u);

	bool hasPlain = false, hasSplit = false;
	for (const auto& p : q.patterns)
	{
		if (p == "% xian%")
			hasPlain = true;
		if (p == "% xi an%")
			hasSplit = true;
	}
	EXPECT_TRUE(hasPlain);
	EXPECT_TRUE(hasSplit);
}

TEST(SegmentQuery, UnsegmentableFallsBackToAbbr)
{
	// "zs" is not a pinyin syllable prefix at any position.
	PinyinQuery q = CPinyinConvert::SegmentQuery("zs");
	EXPECT_FALSE(q.bAnchored);
	EXPECT_TRUE(q.patterns.empty());
}

TEST(SegmentQuery, EnglishWordMatchesBlock)
{
	// "he" is a complete syllable prefix of "hello", so it anchors at word
	// boundaries; "hello" itself is not a syllable prefix, so it falls back
	// to the abbreviation column.
	PinyinQuery q = CPinyinConvert::SegmentQuery("he");
	EXPECT_TRUE(q.bAnchored);
	EXPECT_EQ(q.patterns[0], "% he%");

	PinyinQuery q2 = CPinyinConvert::SegmentQuery("hello");
	EXPECT_FALSE(q2.bAnchored);
	EXPECT_TRUE(q2.patterns.empty());
}

TEST(SegmentQuery, EmptyQuery)
{
	PinyinQuery q = CPinyinConvert::SegmentQuery("");
	EXPECT_FALSE(q.bAnchored);
	EXPECT_TRUE(q.patterns.empty());
}

// ---------------------------------------------------------------------------
// FindAnchoredInStream: in-memory mirror of the SQL boundary semantics
// ---------------------------------------------------------------------------

TEST(FindAnchored, FindsAtSyllableStart)
{
	size_t matchLen = 0;
	size_t pos = CPinyinConvert::FindAnchoredInStream(" zhang san ", "zhangsan", &matchLen);
	EXPECT_EQ(pos, 0u); // the leading boundary space
	EXPECT_EQ(matchLen, 10u); // " zhang san"
}

TEST(FindAnchored, FindsPartialTailAtSyllableStart)
{
	size_t matchLen = 0;
	size_t pos = CPinyinConvert::FindAnchoredInStream(" zhang san ", "zhangs", &matchLen);
	EXPECT_EQ(pos, 0u);
	EXPECT_EQ(matchLen, 8u); // " zhang s"
}

TEST(FindAnchored, RejectsMidSyllable)
{
	// "san" is a complete syllable, so "san" must not match inside
	// "zhang": the only hit is at its own syllable start, the boundary
	// space right before "san" (index 6 of " zhang san ").
	size_t matchLen = 0;
	size_t pos = CPinyinConvert::FindAnchoredInStream(" zhang san ", "san", &matchLen);
	EXPECT_EQ(pos, 6u);
	EXPECT_EQ(matchLen, 4u); // " san"
}

TEST(FindAnchored, UnsegmentableMisses)
{
	EXPECT_EQ(CPinyinConvert::FindAnchoredInStream(" zhang san ", "zs"),
		std::string::npos);
}

TEST(FindAnchored, EnglishBlockHit)
{
	PinyinStreams s = CPinyinConvert::BuildStreams(_T("hello张三"));
	// "he" anchors at word-block starts, hitting the English block "hello".
	size_t matchLen = 0;
	size_t pos = CPinyinConvert::FindAnchoredInStream(s.pinyin, "he", &matchLen);
	ASSERT_NE(pos, std::string::npos);
	EXPECT_EQ(pos, 0u);
	EXPECT_EQ(matchLen, 3u); // " he"
}
