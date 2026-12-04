#pragma once

#include <string>
#include <vector>

namespace xiaoai_plus::cascade {

struct SplitterConfig {
  size_t first_min_chars{6};
  size_t next_min_chars{12};
  size_t max_clause_chars{36};
};

// Incremental streaming sentence splitter for LLM -> TTS pipelining.
// Strips Markdown markers, URLs, and Emoji, and emits the first clause early
// (>= 6 chars on soft or hard punctuation) to minimize time-to-first-audio.
class SentenceSplitter {
 public:
  explicit SentenceSplitter(SplitterConfig cfg = {});

  void Reset();

  // Feeds an incremental UTF-8 text delta from LLM and returns 0..N ready clauses.
  std::vector<std::string> Feed(const std::string& delta);

  // Flushes any remaining buffered text at LLM stream end.
  std::string Flush();

  // Cleans a standalone string (removes Markdown, URLs, Emoji, excess whitespace).
  static std::string CleanText(const std::string& raw);

 private:
  SplitterConfig cfg_;
  std::string buffer_;
  size_t emitted_count_{0};
};

}  // namespace xiaoai_plus::cascade
