/*
 * External scanner for tree-sitter-telora.
 *
 * Handles:
 *   SECTION_LPAREN       '\('
 *   RAW_START/TEXT/END   r"..." / r#"..."# (<= 255 '#')
 *   MULTI_*              `|`-prefixed multiline strings (`"""`, `r"""`, ```` ``` ````, `b"""`)
 *
 * Whitespace outside raw/multiline content belongs to named grammar extras.
 * The scanner never skips leading whitespace before MULTI_TEXT / MULTI_RAW_TEXT
 * so `|   indented` keeps its exact content bytes.
 */

#include "tree_sitter/parser.h"
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

enum TokenType {
  SECTION_LPAREN,
  BLOCK_COMMENT,
  RAW_START,
  RAW_TEXT,
  RAW_END,
  MULTI_STRING_START,
  MULTI_RAW_START,
  MULTI_CONCAT_START,
  MULTI_BYTES_START,
  MULTI_LINE_PREFIX,
  MULTI_TEXT,
  MULTI_RAW_TEXT,
  MULTI_ESCAPE,
  MULTI_CONCAT_ESCAPE,
  MULTI_BYTES_ESCAPE,
  MULTI_QUOTE_END,
  MULTI_CONCAT_END,
};

typedef struct { uint8_t hashes; bool in_raw; } Scanner;

static bool is_hex_digit(int32_t c) {
  return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

static bool is_inline_escape_ws(int32_t c) {
  return c == 0x09 || c == 0x0B || c == 0x0C || c == 0x20 || c == 0x85 || c == 0xA0 ||
         c == 0x1680 || (c >= 0x2000 && c <= 0x200A) || c == 0x2028 || c == 0x2029 ||
         c == 0x202F || c == 0x205F || c == 0x3000;
}

static bool scan_section_lparen(TSLexer *lexer) {
  if (lexer->lookahead != '\\') return false;
  lexer->advance(lexer, false);
  if (lexer->lookahead != '(') return false;
  lexer->advance(lexer, false);
  return true;
}

static bool scan_block_comment(TSLexer *lexer) {
  if (lexer->eof(lexer) || lexer->lookahead != '/') return false;
  lexer->advance(lexer, false);
  if (lexer->eof(lexer) || lexer->lookahead != '*') return false;
  lexer->advance(lexer, false);

  unsigned depth = 1;
  while (depth > 0) {
    if (lexer->eof(lexer)) return false;
    int32_t c = lexer->lookahead;
    if (c == '/') {
      lexer->advance(lexer, false);
      if (!lexer->eof(lexer) && lexer->lookahead == '*') {
        lexer->advance(lexer, false);
        depth++;
      }
      continue;
    }
    if (c == '*') {
      lexer->advance(lexer, false);
      if (!lexer->eof(lexer) && lexer->lookahead == '/') {
        lexer->advance(lexer, false);
        depth--;
      }
      continue;
    }
    lexer->advance(lexer, false);
  }
  lexer->mark_end(lexer);
  lexer->result_symbol = BLOCK_COMMENT;
  return true;
}

static bool scan_triple(TSLexer *lexer, int32_t ch, enum TokenType symbol) {
  for (int i = 0; i < 3; i++) {
    if (lexer->eof(lexer) || lexer->lookahead != ch) return false;
    lexer->advance(lexer, false);
  }
  lexer->mark_end(lexer);
  lexer->result_symbol = symbol;
  return true;
}

static bool scan_prefixed_triple(TSLexer *lexer, int32_t prefix, enum TokenType symbol) {
  if (lexer->eof(lexer) || lexer->lookahead != prefix) return false;
  lexer->advance(lexer, false);
  return scan_triple(lexer, '"', symbol);
}

static bool scan_raw_or_multi_raw_start(
    Scanner *scanner, TSLexer *lexer, bool allow_raw, bool allow_multi_raw) {
  /* assumes lookahead at 'r'. */
  lexer->advance(lexer, false); /* r */
  uint8_t hashes = 0;
  while (lexer->lookahead == '#') {
    lexer->advance(lexer, false);
    if (hashes == 255) return false;
    hashes++;
  }
  if (lexer->eof(lexer) || lexer->lookahead != '"') return false;
  lexer->advance(lexer, false);
  lexer->mark_end(lexer);

  if (hashes == 0 && allow_multi_raw && !lexer->eof(lexer) && lexer->lookahead == '"') {
    lexer->advance(lexer, false);
    if (!lexer->eof(lexer) && lexer->lookahead == '"') {
      lexer->advance(lexer, false);
      lexer->mark_end(lexer);
      lexer->result_symbol = MULTI_RAW_START;
      return true;
    }
  }

  if (allow_raw) {
    scanner->hashes = hashes;
    scanner->in_raw = true;
    lexer->result_symbol = RAW_START;
    return true;
  }
  return false;
}

static bool scan_raw_content(Scanner *scanner, TSLexer *lexer) {
  bool content = false;
  unsigned steps = 0;
  lexer->mark_end(lexer);
  for (;;) {
    if (steps++ == 1024 && content) {
      lexer->result_symbol = RAW_TEXT;
      return true;
    }
    if (lexer->eof(lexer)) {
      lexer->result_symbol = RAW_TEXT;
      return content;
    }
    if (lexer->lookahead == '"') {
      lexer->advance(lexer, false);
      uint8_t seen = 0;
      while (lexer->lookahead == '#' && seen < scanner->hashes) {
        lexer->advance(lexer, false);
        seen++;
      }
      if (seen == scanner->hashes) {
        if (content) {
          lexer->result_symbol = RAW_TEXT;
        } else {
          lexer->mark_end(lexer);
          lexer->result_symbol = RAW_END;
          scanner->in_raw = false;
        }
        return true;
      }
      content = true;
      lexer->mark_end(lexer);
      continue;
    }
    lexer->advance(lexer, false);
    content = true;
    lexer->mark_end(lexer);
  }
}

static bool scan_multi_text(TSLexer *lexer, bool stop_at_backslash, enum TokenType symbol) {
  bool content = false;
  unsigned steps = 0;
  lexer->mark_end(lexer);
  while (!lexer->eof(lexer)) {
    int32_t c = lexer->lookahead;
    if (c == '\r' || c == '\n' || (stop_at_backslash && c == '\\')) {
      break;
    }
    if (steps++ == 1024 && content) {
      break;
    }
    lexer->advance(lexer, false);
    content = true;
    lexer->mark_end(lexer);
  }
  if (!content) return false;
  lexer->result_symbol = symbol;
  return true;
}

static bool scan_multi_escape(TSLexer *lexer, enum TokenType symbol) {
  bool is_concat = symbol == MULTI_CONCAT_ESCAPE;
  bool is_bytes = symbol == MULTI_BYTES_ESCAPE;
  int32_t delim = is_concat ? '`' : '"';

  lexer->advance(lexer, false); /* '\' */
  lexer->mark_end(lexer);
  if (lexer->eof(lexer)) {
    lexer->result_symbol = symbol;
    return true;
  }
  int32_t c = lexer->lookahead;
  if (is_concat && c == '{') {
    /* Let grammar parse interpolation `\{ expr }`. */
    return false;
  }
  if (c == '\r' || c == '\n') {
    /* Trailing-whitespace anchor: keep 1-byte `\`, leave newline for grammar. */
    lexer->result_symbol = symbol;
    return true;
  }
  if (is_bytes) {
    if (c == 'n' || c == 'r' || c == 't' || c == '"' || c == '\\') {
      lexer->advance(lexer, false);
      lexer->mark_end(lexer);
    }
    lexer->result_symbol = symbol;
    return true;
  }
  if (c == 'u') {
    lexer->advance(lexer, false);
    if (!lexer->eof(lexer) && lexer->lookahead == '{') {
      lexer->advance(lexer, false);
      int count = 0;
      while (count < 6 && !lexer->eof(lexer) && is_hex_digit(lexer->lookahead)) {
        lexer->advance(lexer, false);
        count++;
      }
      if (count >= 1 && !lexer->eof(lexer) && lexer->lookahead == '}') {
        lexer->advance(lexer, false);
        lexer->mark_end(lexer);
      }
    }
    lexer->result_symbol = symbol;
    return true;
  }
  if (c == 'x') {
    lexer->advance(lexer, false);
    int count = 0;
    while (count < 2 && !lexer->eof(lexer) && is_hex_digit(lexer->lookahead)) {
      lexer->advance(lexer, false);
      count++;
    }
    if (count == 2) {
      lexer->mark_end(lexer);
    }
    lexer->result_symbol = symbol;
    return true;
  }
  if (is_inline_escape_ws(c)) {
    unsigned steps = 0;
    while (!lexer->eof(lexer) && is_inline_escape_ws(lexer->lookahead)) {
      if (steps++ == 1024) break;
      lexer->advance(lexer, false);
      lexer->mark_end(lexer);
    }
    lexer->result_symbol = symbol;
    return true;
  }
  if (c == '0' || c == 'n' || c == 'r' || c == 't' || c == '\\' || c == delim) {
    lexer->advance(lexer, false);
    lexer->mark_end(lexer);
  }
  lexer->result_symbol = symbol;
  return true;
}

void *tree_sitter_telora_external_scanner_create(void) {
  return calloc(1, sizeof(Scanner));
}

void tree_sitter_telora_external_scanner_destroy(void *payload) {
  free(payload);
}

unsigned tree_sitter_telora_external_scanner_serialize(
    void *payload, char *buffer) {
  Scanner *scanner = payload;
  buffer[0] = scanner->hashes;
  buffer[1] = scanner->in_raw;
  return 2;
}

void tree_sitter_telora_external_scanner_deserialize(
    void *payload, const char *buffer, unsigned length) {
  Scanner *scanner = payload;
  scanner->hashes = length == 2 ? (uint8_t)buffer[0] : 0;
  scanner->in_raw = length == 2 && buffer[1] != 0;
}

bool tree_sitter_telora_external_scanner_scan(
    void *payload, TSLexer *lexer, const bool *valid_symbols) {
  Scanner *scanner = payload;

  // Recovery can enable every external token. Do not enter string mode there.
  if (valid_symbols[RAW_START] && valid_symbols[RAW_END]) return false;
  if (valid_symbols[MULTI_STRING_START] && valid_symbols[MULTI_QUOTE_END]) return false;

  if (scanner->in_raw && (valid_symbols[RAW_TEXT] || valid_symbols[RAW_END])) {
    return scan_raw_content(scanner, lexer);
  }

  // Multiline line-body tokens must run before extras can steal leading spaces.
  if (valid_symbols[MULTI_RAW_TEXT]) {
    return scan_multi_text(lexer, false, MULTI_RAW_TEXT);
  }
  if (valid_symbols[MULTI_TEXT] && !lexer->eof(lexer) &&
      lexer->lookahead != '\\' && lexer->lookahead != '\r' && lexer->lookahead != '\n') {
    return scan_multi_text(lexer, true, MULTI_TEXT);
  }
  if (!lexer->eof(lexer) && lexer->lookahead == '\\') {
    if (valid_symbols[MULTI_CONCAT_ESCAPE]) {
      return scan_multi_escape(lexer, MULTI_CONCAT_ESCAPE);
    }
    if (valid_symbols[MULTI_BYTES_ESCAPE]) {
      return scan_multi_escape(lexer, MULTI_BYTES_ESCAPE);
    }
    if (valid_symbols[MULTI_ESCAPE]) {
      return scan_multi_escape(lexer, MULTI_ESCAPE);
    }
  }

  // Line-start tokens (let grammar extras consume leading indentation).
  if (valid_symbols[MULTI_LINE_PREFIX] && lexer->lookahead == '|') {
    lexer->advance(lexer, false);
    if (!lexer->eof(lexer) && lexer->lookahead == ' ') {
      lexer->advance(lexer, false);
    }
    lexer->mark_end(lexer);
    lexer->result_symbol = MULTI_LINE_PREFIX;
    return true;
  }
  if (valid_symbols[MULTI_QUOTE_END] && lexer->lookahead == '"') {
    return scan_triple(lexer, '"', MULTI_QUOTE_END);
  }
  if (valid_symbols[MULTI_CONCAT_END] && lexer->lookahead == '`') {
    return scan_triple(lexer, '`', MULTI_CONCAT_END);
  }

  // Section LParen, nestable block comments, and opening delimiters.
  if (valid_symbols[BLOCK_COMMENT] && lexer->lookahead == '/') {
    return scan_block_comment(lexer);
  }
  if (valid_symbols[SECTION_LPAREN] && lexer->lookahead == '\\') {
    if (scan_section_lparen(lexer)) {
      lexer->result_symbol = SECTION_LPAREN;
      return true;
    }
    return false;
  }
  if (valid_symbols[MULTI_STRING_START] && lexer->lookahead == '"') {
    return scan_triple(lexer, '"', MULTI_STRING_START);
  }
  if (valid_symbols[MULTI_CONCAT_START] && lexer->lookahead == '`') {
    return scan_triple(lexer, '`', MULTI_CONCAT_START);
  }
  if (valid_symbols[MULTI_BYTES_START] && lexer->lookahead == 'b') {
    return scan_prefixed_triple(lexer, 'b', MULTI_BYTES_START);
  }
  if ((valid_symbols[RAW_START] || valid_symbols[MULTI_RAW_START]) && lexer->lookahead == 'r') {
    return scan_raw_or_multi_raw_start(
        scanner, lexer, valid_symbols[RAW_START], valid_symbols[MULTI_RAW_START]);
  }

  return false;
}
