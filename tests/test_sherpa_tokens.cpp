#include <array>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <string>

#include "daemon/asr/sherpa_tokens.h"
#include "daemon/asr/vad_segmentation.h"

namespace {
using vinput::daemon::asr::sherpa::AlignTokens;
using vinput::daemon::asr::sherpa::AppendSegment;
using vinput::daemon::asr::sherpa::NeedsJoinSpace;
using vinput::daemon::asr::sherpa::TokenOffset;
using vinput::daemon::asr::sherpa::Transcript;

void Check(bool ok, int line) {
  if (!ok) {
    std::cerr << "Token alignment failed at line " << line << '\n';
    std::abort();
  }
}

void TestMixedText() {
  constexpr std::array pieces = {" 昨", " 天", " ", "M", "on", "da", "y", " ,", " today"};
  constexpr std::array times = {0.96F, 1.28F, 2.2F, 2.24F, 2.32F, 2.56F, 2.84F, 3.64F, 4.12F};
  const std::string text = "昨天 Monday, today";
  const auto tokens = AlignTokens(text, pieces, times);
  Check(tokens.size() == 9, __LINE__);
  Check(tokens[2].text == " " && tokens[4].text == "on" && tokens[4].offset_ms == 2320, __LINE__);
  std::string joined;
  for (const auto& token : tokens) {
    joined += token.text;
  }
  Check(joined == text, __LINE__);
  Check(AlignTokens("昨天 Tuesday", pieces, times).empty(), __LINE__);
  Check(AlignTokens(text, pieces, {}).empty(), __LINE__);
  Check(AlignTokens(text, {}, times).empty(), __LINE__);
}

void TestSegmentWhitespace() {
  constexpr std::array first = {"hello"};
  constexpr std::array second = {" world"};
  constexpr std::array start = {0.0F};
  constexpr std::array later = {0.5F};
  const auto join = [&](const std::string& left, const std::string& right) {
    Transcript out{.text = left, .tokens = AlignTokens(left, first, start)};
    AppendSegment(out, {.text = right, .tokens = AlignTokens(right, second, later)});
    Check(out.tokens.size() == 2, __LINE__);
    Check(out.tokens[0].text + out.tokens[1].text == out.text, __LINE__);
    Check(out.tokens[0].offset_ms == 0 && out.tokens[1].offset_ms == 500, __LINE__);
    return out.text;
  };
  Check(join("hello", " world") == "hello world", __LINE__);
  Check(join("hello ", "world") == "hello world", __LINE__);
  Check(join("hello", "world") == "hello world", __LINE__);
  Check(join(" hello ", " world ") == " hello  world ", __LINE__);
  Check(AlignTokens("hello!", first, start).empty(), __LINE__);
}

void TestWordJoinScriptsAndTokens() {
  Check(NeedsJoinSpace("hello", "world"), __LINE__);
  Check(NeedsJoinSpace("v2", "beta"), __LINE__);
  Check(NeedsJoinSpace("café", "latte"), __LINE__);
  Check(NeedsJoinSpace("naïve", "über"), __LINE__);
  Check(NeedsJoinSpace("привет", "мир"), __LINE__);
  Check(NeedsJoinSpace("안녕", "하세요"), __LINE__);
  Check(NeedsJoinSpace("한국어", "2"), __LINE__);

  Check(!NeedsJoinSpace("", "world"), __LINE__);
  Check(!NeedsJoinSpace("hello", ""), __LINE__);
  Check(!NeedsJoinSpace("你好", "世界"), __LINE__);
  Check(!NeedsJoinSpace("こん", "にちは"), __LINE__);
  Check(!NeedsJoinSpace("カタ", "カナ"), __LINE__);
  Check(!NeedsJoinSpace("你好", "world"), __LINE__);
  Check(!NeedsJoinSpace("hello", "世界"), __LINE__);
  Check(!NeedsJoinSpace("hello", ","), __LINE__);
  // Non-decimal numerals (ideographic zero, circled digits) must not trigger a join space.
  Check(!NeedsJoinSpace("二〇", "〇年"), __LINE__);
  Check(!NeedsJoinSpace("①", "②"), __LINE__);
  // CJK punctuation carries Hangul in Script_Extensions and must not trigger a join space.
  Check(!NeedsJoinSpace("안녕。", "하세요"), __LINE__);
  Check(!NeedsJoinSpace("안녕、", "하세요"), __LINE__);
  Check(!NeedsJoinSpace("hello", "。"), __LINE__);
  // Malformed or truncated UTF-8 at either boundary degrades safely to no space.
  Check(!NeedsJoinSpace("\xC3", "world"), __LINE__);
  Check(!NeedsJoinSpace("a\x80\x80\x80\x80", "b"), __LINE__);
  Check(!NeedsJoinSpace("\xC3\xA9\x80", "b"), __LINE__);
  Check(!NeedsJoinSpace("hello", "\x80"), __LINE__);

  const auto join_pair = [](const char* left, const char* right) {
    const std::array left_pieces = {left};
    const std::array right_pieces = {right};
    constexpr std::array start = {0.0F};
    constexpr std::array later = {0.5F};
    Transcript out{.text = left, .tokens = AlignTokens(left, left_pieces, start)};
    AppendSegment(out, {.text = right, .tokens = AlignTokens(right, right_pieces, later)});
    Check(out.tokens.size() == 2, __LINE__);
    Check(out.tokens[0].text + out.tokens[1].text == out.text, __LINE__);
    Check(out.tokens[0].offset_ms == 0 && out.tokens[1].offset_ms == 500, __LINE__);
    return out.text;
  };
  Check(join_pair("café", "latte") == "café latte", __LINE__);
  Check(join_pair("안녕", "하세요") == "안녕 하세요", __LINE__);
  Check(join_pair("你好", "世界") == "你好世界", __LINE__);
  Check(join_pair("二〇", "〇年") == "二〇〇年", __LINE__);
  Check(join_pair("안녕。", "하세요") == "안녕。하세요", __LINE__);
}

void TestOffsets() {
  const VadSegment segment{.samples = {}, .ranges = {{8000, 3200}, {32000, 6400}}};
  Check(TokenOffset(0.0F, &segment) == 500, __LINE__);
  Check(TokenOffset(0.2F, &segment) == 2000, __LINE__);
  Check(!TokenOffset(0.6F, &segment).has_value(), __LINE__);
  Check(!TokenOffset(-0.1F, nullptr).has_value(), __LINE__);
  Check(!TokenOffset(std::numeric_limits<float>::quiet_NaN(), nullptr).has_value(), __LINE__);
}
} // namespace

int main() {
  TestMixedText();
  TestSegmentWhitespace();
  TestWordJoinScriptsAndTokens();
  TestOffsets();
  return 0;
}
