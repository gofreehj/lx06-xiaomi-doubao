#include "cascade/sentence_splitter.hpp"

#include <cctype>
#include <cstdint>

namespace xiaoai_plus::cascade {
namespace {

// Decodes one UTF-8 codepoint starting at s[pos], advancing pos.
uint32_t NextCodepoint(const std::string& s, size_t* pos) {
  const unsigned char c = static_cast<unsigned char>(s[*pos]);
  if (c < 0x80) {
    ++(*pos);
    return c;
  }
  if ((c & 0xE0) == 0xC0 && *pos + 1 < s.size()) {
    uint32_t cp = ((c & 0x1F) << 6) | (static_cast<unsigned char>(s[*pos + 1]) & 0x3F);
    *pos += 2;
    return cp;
  }
  if ((c & 0xF0) == 0xE0 && *pos + 2 < s.size()) {
    uint32_t cp = ((c & 0x0F) << 12) |
                  ((static_cast<unsigned char>(s[*pos + 1]) & 0x3F) << 6) |
                  (static_cast<unsigned char>(s[*pos + 2]) & 0x3F);
    *pos += 3;
    return cp;
  }
  if ((c & 0xF8) == 0xF0 && *pos + 3 < s.size()) {
    uint32_t cp = ((c & 0x07) << 18) |
                  ((static_cast<unsigned char>(s[*pos + 1]) & 0x3F) << 12) |
                  ((static_cast<unsigned char>(s[*pos + 2]) & 0x3F) << 6) |
                  (static_cast<unsigned char>(s[*pos + 3]) & 0x3F);
    *pos += 4;
    return cp;
  }
  ++(*pos);
  return 0xFFFD;
}

bool IsEmojiOrSymbol(uint32_t cp) {
  if (cp >= 0x1F000 && cp <= 0x1FAFF) return true;
  if (cp >= 0x2600 && cp <= 0x27BF) return true;
  if (cp == 0xFE0F || cp == 0x200D) return true;  // variation selector / ZWJ
  return false;
}

bool IsHardBreak(uint32_t cp) {
  return cp == U'。' || cp == U'！' || cp == U'？' || cp == '!' || cp == '?' || cp == '\n';
}

bool IsSoftBreak(uint32_t cp) {
  return cp == U'，' || cp == U'、' || cp == U'；' || cp == U'：' ||
         cp == ',' || cp == ';' || cp == ':';
}

bool IsSpeakableChar(uint32_t cp) {
  if (cp <= 0x20) return false;
  if (IsHardBreak(cp) || IsSoftBreak(cp)) return false;
  if (cp == '.' || cp == U'“' || cp == U'”' || cp == U'（' || cp == U'）' ||
      cp == '(' || cp == ')' || cp == '"' || cp == '\'' || cp == '-') {
    return false;
  }
  return true;
}

size_t CountSpeakableChars(const std::string& s) {
  size_t pos = 0;
  size_t n = 0;
  while (pos < s.size()) {
    uint32_t cp = NextCodepoint(s, &pos);
    if (IsSpeakableChar(cp)) ++n;
  }
  return n;
}

std::string StripMarkdownLinksAndUrls(const std::string& raw) {
  std::string out;
  out.reserve(raw.size());
  size_t i = 0;
  while (i < raw.size()) {
    // Convert [label](url) -> label
    if (raw[i] == '[') {
      size_t rb = raw.find("](", i + 1);
      if (rb != std::string::npos) {
        size_t rp = raw.find(')', rb + 2);
        if (rp != std::string::npos) {
          out.append(raw, i + 1, rb - (i + 1));
          i = rp + 1;
          continue;
        }
      }
    }
    // Strip bare http:// or https:// URLs
    if (raw.compare(i, 7, "http://") == 0 || raw.compare(i, 8, "https://") == 0) {
      while (i < raw.size() && !std::isspace(static_cast<unsigned char>(raw[i])) &&
             raw[i] != ')' && raw[i] != ']') {
        ++i;
      }
      continue;
    }
    out.push_back(raw[i]);
    ++i;
  }
  return out;
}

std::string TrimSpaces(const std::string& s) {
  size_t b = 0;
  while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
  size_t e = s.size();
  while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
  return s.substr(b, e - b);
}

}  // namespace

SentenceSplitter::SentenceSplitter(SplitterConfig cfg) : cfg_(cfg) {}

void SentenceSplitter::Reset() {
  buffer_.clear();
  emitted_count_ = 0;
}

std::string SentenceSplitter::CleanText(const std::string& raw) {
  const std::string no_urls = StripMarkdownLinksAndUrls(raw);
  std::string out;
  out.reserve(no_urls.size());

  size_t pos = 0;
  bool prev_space = false;
  while (pos < no_urls.size()) {
    const size_t start = pos;
    const uint32_t cp = NextCodepoint(no_urls, &pos);
    if (IsEmojiOrSymbol(cp)) continue;
    // Strip common Markdown formatting symbols
    if (cp == '*' || cp == '#' || cp == '`' || cp == '~' || cp == '>' || cp == '_') {
      continue;
    }
    if (cp == '\r' || cp == '\t' || cp == ' ') {
      if (!prev_space && !out.empty()) {
        out.push_back(' ');
        prev_space = true;
      }
      continue;
    }
    prev_space = false;
    out.append(no_urls, start, pos - start);
  }
  return TrimSpaces(out);
}

std::vector<std::string> SentenceSplitter::Feed(const std::string& delta) {
  std::vector<std::string> clauses;
  if (delta.empty()) return clauses;

  buffer_ += delta;

  // Scan buffer for valid split points
  size_t pos = 0;
  size_t speakable = 0;
  size_t cut_pos = 0;

  while (pos < buffer_.size()) {
    const uint32_t cp = NextCodepoint(buffer_, &pos);
    if (IsSpeakableChar(cp)) {
      ++speakable;
    }

    const bool is_first = (emitted_count_ == 0);
    const bool hard = IsHardBreak(cp);
    bool soft = IsSoftBreak(cp);
    // Do not split on ASCII ':' inside URLs ("https://") or times ("12:30").
    if (soft && cp == ':' && pos < buffer_.size()) {
      const char next_ch = buffer_[pos];
      if (next_ch == '/' || std::isdigit(static_cast<unsigned char>(next_ch))) {
        soft = false;
      }
    }

    bool should_split = false;
    if (is_first) {
      if ((hard || soft) && speakable >= cfg_.first_min_chars) {
        should_split = true;
      } else if (hard && speakable >= cfg_.next_min_chars) {
        should_split = true;
      }
    } else {
      if (hard && speakable >= cfg_.next_min_chars) {
        should_split = true;
      } else if (soft && speakable >= cfg_.max_clause_chars) {
        should_split = true;
      }
    }

    if (should_split) {
      std::string piece = CleanText(buffer_.substr(cut_pos, pos - cut_pos));
      if (CountSpeakableChars(piece) > 0) {
        clauses.push_back(std::move(piece));
        ++emitted_count_;
      }
      cut_pos = pos;
      speakable = 0;
    }
  }

  if (cut_pos > 0) {
    buffer_.erase(0, cut_pos);
  }
  return clauses;
}

std::string SentenceSplitter::Flush() {
  std::string piece = CleanText(buffer_);
  buffer_.clear();
  if (CountSpeakableChars(piece) == 0) return {};
  ++emitted_count_;
  return piece;
}

}  // namespace xiaoai_plus::cascade
