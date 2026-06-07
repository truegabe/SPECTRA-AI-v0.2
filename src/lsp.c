/* lsp.c — Minimal LSP server for SPECTRA
 *
 * Implements a JSON-RPC 2.0 server over stdin/stdout using the
 * Content-Length framing defined by the Language Server Protocol spec.
 *
 * Supported LSP methods:
 *   initialize             — return server capabilities
 *   initialized            — no-op notification
 *   shutdown               — set shutdown flag, respond null
 *   exit                   — exit(0) or exit(1) depending on shutdown flag
 *   textDocument/didOpen   — parse document, publish diagnostics
 *   textDocument/didChange — re-parse document, publish diagnostics
 *   textDocument/completion — return keyword/builtin completions
 *   textDocument/hover     — hover docs for builtins + user-defined funcs
 *   textDocument/definition — go-to-definition for user-defined funcs/vars
 *   $/cancelRequest        — ignored
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

#ifdef _WIN32
#include <io.h>
#include <fcntl.h>
#endif

#include "lsp.h"
#include "lexer.h"
#include "parser.h"

/* =========================================================
 * Internal constants
 * ========================================================= */

#define LSP_MAX_DIAGS     100000
#define LSP_BUF_SIZE      (4 * 1024 * 1024)   /* 256 KB response buffer */
#define LSP_READ_BUF      (16 * 1024 * 1024)  /* 1 MB for large source texts */

/* =========================================================
 * Diagnostic record
 * ========================================================= */

typedef struct {
    int  line;       /* 0-based */
    int  col;        /* 0-based */
    int  end_line;
    int  end_col;
    char message[512];
} LspDiagnostic;

/* =========================================================
 * JSON-RPC framing helpers
 * ========================================================= */

/* Read one LSP message from stdin.
 * Returns heap-allocated JSON string (caller must free), or NULL on EOF/error. */
static char* lsp_read_message(void) {
    /* Read headers until blank line */
    int content_length = -1;
    char line[512];

    while (1) {
        /* Read a header line (CR LF or LF terminated) */
        int i = 0;
        int c;
        while (i < (int)sizeof(line) - 1) {
            c = fgetc(stdin);
            if (c == EOF) return NULL;
            if (c == '\n') break;
            if (c == '\r') continue;   /* skip CR */
            line[i++] = (char)c;
        }
        line[i] = '\0';

        if (i == 0) break;  /* blank line → end of headers */

        /* Parse Content-Length */
        if (strncmp(line, "Content-Length:", 15) == 0) {
            content_length = atoi(line + 15);
        }
        /* Ignore other headers (Content-Type, etc.) */
    }

    if (content_length <= 0) return NULL;

    char* body = (char*)malloc((size_t)content_length + 1);
    if (!body) return NULL;

    size_t nread = fread(body, 1, (size_t)content_length, stdin);
    if ((int)nread != content_length) {
        free(body);
        return NULL;
    }
    body[content_length] = '\0';
    return body;
}

/* Write one LSP message to stdout with Content-Length framing. */
static void lsp_send(const char* json) {
    int len = (int)strlen(json);
    fprintf(stdout, "Content-Length: %d\r\n\r\n%s", len, json);
    fflush(stdout);
}

/* =========================================================
 * Minimal JSON field extraction
 * ========================================================= */

/* Extract an integer field "key": N  → store in *out, return 1 on success. */
static int json_get_int(const char* json, const char* key, long* out) {
    char search[64];
    snprintf(search, sizeof(search), "\"%s\":", key);
    const char* p = strstr(json, search);
    if (!p) return 0;
    p += strlen(search);
    while (*p == ' ' || *p == '\t') p++;
    /* Handle "null" id */
    if (strncmp(p, "null", 4) == 0) { *out = -1; return 1; }
    if (*p == '"') return 0;  /* string id — not handled here */
    char* end;
    *out = strtol(p, &end, 10);
    return (end != p);
}

/* Extract a quoted string field "key": "value" into buf (max buflen bytes).
 * Handles basic JSON string escapes: \n \r \t \\ \" \/ \uXXXX (BMP, Latin-1 range only). */
static int json_get_string(const char* json, const char* key, char* buf, int buflen) {
    char search[128];
    snprintf(search, sizeof(search), "\"%s\":\"", key);
    const char* p = strstr(json, search);
    if (!p) {
        /* Try with space after colon */
        snprintf(search, sizeof(search), "\"%s\": \"", key);
        p = strstr(json, search);
        if (!p) return 0;
        p += strlen(search) - 1;  /* put p at opening quote */
    } else {
        p += strlen(search) - 1;  /* put p at opening quote */
    }

    if (*p != '"') return 0;
    p++;  /* skip opening quote */

    int i = 0;
    while (*p && i < buflen - 1) {
        if (*p == '\\') {
            p++;
            switch (*p) {
                case 'n':  buf[i++] = '\n'; break;
                case 'r':  buf[i++] = '\r'; break;
                case 't':  buf[i++] = '\t'; break;
                case '\\': buf[i++] = '\\'; break;
                case '"':  buf[i++] = '"';  break;
                case '/':  buf[i++] = '/';  break;
                case 'u': {
                    /* \uXXXX — decode BMP codepoints */
                    if (strlen(p) >= 5) {
                        char hex[5] = {p[1], p[2], p[3], p[4], 0};
                        unsigned int cp = (unsigned int)strtoul(hex, NULL, 16);
                        if (cp < 0x80) {
                            buf[i++] = (char)cp;
                        } else if (cp < 0x800) {
                            if (i + 1 < buflen - 1) {
                                buf[i++] = (char)(0xC0 | (cp >> 6));
                                buf[i++] = (char)(0x80 | (cp & 0x3F));
                            }
                        } else {
                            if (i + 2 < buflen - 1) {
                                buf[i++] = (char)(0xE0 | (cp >> 12));
                                buf[i++] = (char)(0x80 | ((cp >> 6) & 0x3F));
                                buf[i++] = (char)(0x80 | (cp & 0x3F));
                            }
                        }
                        p += 4;  /* skip XXXX (p++ below skips u) */
                    }
                    break;
                }
                default: buf[i++] = *p; break;
            }
            p++;
        } else if (*p == '"') {
            break;
        } else {
            buf[i++] = *p++;
        }
    }
    buf[i] = '\0';
    return 1;
}

/* Extract the text field from contentChanges[0].
 * LSP didChange sends: "contentChanges":[{"text":"..."}]  */
static int json_get_change_text(const char* json, char* buf, int buflen) {
    const char* p = strstr(json, "\"contentChanges\"");
    if (!p) return 0;
    /* Find first { after the [ */
    p = strchr(p, '[');
    if (!p) return 0;
    p = strchr(p, '{');
    if (!p) return 0;
    /* Now extract "text" from this sub-object */
    return json_get_string(p, "text", buf, buflen);
}

/* Extract method string from JSON message */
static int json_get_method(const char* json, char* buf, int buflen) {
    return json_get_string(json, "method", buf, buflen);
}

/* Escape a string for JSON: writes into buf, returns number of chars written.
 * Converts special chars to \n, \t, \\, \" sequences. */
static int json_escape(const char* src, char* buf, int buflen) {
    int i = 0;
    for (const char* p = src; *p && i < buflen - 2; p++) {
        unsigned char c = (unsigned char)*p;
        if      (c == '"')  { buf[i++] = '\\'; buf[i++] = '"';  }
        else if (c == '\\') { buf[i++] = '\\'; buf[i++] = '\\'; }
        else if (c == '\n') { buf[i++] = '\\'; buf[i++] = 'n';  }
        else if (c == '\r') { buf[i++] = '\\'; buf[i++] = 'r';  }
        else if (c == '\t') { buf[i++] = '\\'; buf[i++] = 't';  }
        else if (c < 0x20)  {
            /* Control character — encode as \uXXXX */
            if (i + 6 < buflen - 1) {
                i += snprintf(buf + i, (size_t)(buflen - i), "\\u%04x", c);
            }
        } else {
            buf[i++] = (char)c;
        }
    }
    buf[i] = '\0';
    return i;
}

/* =========================================================
 * Diagnostic collection via SPECTRA parser
 * ========================================================= */

/* Parse error message strings of the form produced by parser.c.
 * The parser stores errors as plain text in error_msgs[].
 * We try to extract "line N:M: message" or "line N: message" patterns.
 * Falls back to line 0, col 0 with the raw message if no line info found. */
static void parse_error_location(const char* msg, int* out_line, int* out_col,
                                  char* out_msg, int msg_buflen) {
    *out_line = 0;
    *out_col  = 0;

    /* Try pattern: "line N:M: text" or "line N: text" (case-insensitive start) */
    const char* p = msg;

    /* Skip optional leading whitespace */
    while (*p == ' ' || *p == '\t') p++;

    /* Check for "line " prefix */
    if (strncmp(p, "line ", 5) == 0 || strncmp(p, "Line ", 5) == 0) {
        p += 5;
        char* end;
        long ln = strtol(p, &end, 10);
        if (end != p) {
            *out_line = (int)(ln - 1);  /* convert 1-based → 0-based */
            if (*out_line < 0) *out_line = 0;
            p = end;
            if (*p == ':') {
                p++;
                long col = strtol(p, &end, 10);
                if (end != p) {
                    *out_col = (int)(col - 1);
                    if (*out_col < 0) *out_col = 0;
                    p = end;
                }
                if (*p == ':') p++;
                while (*p == ' ') p++;
            }
        }
    }

    strncpy(out_msg, p[0] ? p : msg, (size_t)(msg_buflen - 1));
    out_msg[msg_buflen - 1] = '\0';
}

/* Run the SPECTRA lexer+parser on source text.
 * Fills out[] with up to max_diags diagnostics.
 * Returns number of diagnostics collected. */
static int collect_diagnostics(const char* source, LspDiagnostic* out, int max_diags) {
    int count = 0;

    Lexer* lex = lexer_new(source);
    if (!lexer_tokenize(lex)) {
        /* Lex error */
        if (count < max_diags) {
            LspDiagnostic* d = &out[count++];
            d->line     = 0;
            d->col      = 0;
            d->end_line = 0;
            d->end_col  = 1;
            /* Try to extract line from lex error */
            parse_error_location(lex->error_msg,
                                  &d->line, &d->col,
                                  d->message, sizeof(d->message));
            d->end_line = d->line;
            d->end_col  = d->col + 1;
        }
        lexer_free(lex);
        return count;
    }

    Parser* parser = parser_new(lex->tokens, lex->tok_count);
    ASTNode* program = parser_parse(parser);

    if (parser->had_error) {
        if (parser->error_count > 0) {
            for (int ei = 0; ei < parser->error_count && count < max_diags; ei++) {
                LspDiagnostic* d = &out[count++];
                parse_error_location(parser->error_msgs[ei],
                                      &d->line, &d->col,
                                      d->message, sizeof(d->message));
                d->end_line = d->line;
                d->end_col  = d->col + 80;  /* extend to end of token (approx) */
            }
        } else if (parser->error_msg[0] && count < max_diags) {
            LspDiagnostic* d = &out[count++];
            parse_error_location(parser->error_msg,
                                  &d->line, &d->col,
                                  d->message, sizeof(d->message));
            d->end_line = d->line;
            d->end_col  = d->col + 80;
        }
    }

    if (program) node_free(program);
    parser_free(parser);
    lexer_free(lex);
    return count;
}

/* =========================================================
 * Completion keywords / builtins
 * ========================================================= */

static const char* s_keywords[] = {
    "func", "if", "elif", "else", "for", "while", "return", "import",
    "from", "as", "match", "and", "or", "not", "true", "false", "null",
    "break", "continue", "try", "except", "struct", "yield", "lambda",
    "enum", "predict", "show", "var", "super", "in", "is",
    NULL
};

static const char* s_builtins[] = {
    "print", "len", "range", "int", "float", "str", "bool", "list",
    "dict", "type", "assert", "sorted", "map", "filter", "reduce",
    "any", "all", "sum", "min", "max", "abs", "sqrt", "sin", "cos",
    "tan", "atan2", "log", "exp", "round", "floor", "ceil", "pow",
    "pi", "e", "gaussian", "discrete", "zeros", "ones", "random_wave",
    NULL
};

/* =========================================================
 * LSP response builders
 * ========================================================= */

/* Build an initialize response */
static void send_initialize_response(long id) {
    static char buf[LSP_BUF_SIZE];
    snprintf(buf, sizeof(buf),
        "{"
          "\"jsonrpc\":\"2.0\","
          "\"id\":%ld,"
          "\"result\":{"
            "\"capabilities\":{"
              "\"textDocumentSync\":{"
                "\"openClose\":true,"
                "\"change\":1"
              "},"
              "\"completionProvider\":{"
                "\"triggerCharacters\":[\".\"]"
              "},"
              "\"hoverProvider\":true,"
              "\"definitionProvider\":true"
            "},"
            "\"serverInfo\":{"
              "\"name\":\"spectra-lsp\","
              "\"version\":\"0.1.0\""
            "}"
          "}"
        "}",
        id);
    lsp_send(buf);
}

/* Build a null result response (for shutdown) */
static void send_null_response(long id) {
    static char buf[256];
    snprintf(buf, sizeof(buf),
        "{\"jsonrpc\":\"2.0\",\"id\":%ld,\"result\":null}",
        id);
    lsp_send(buf);
}

/* Build a publishDiagnostics notification */
static void send_diagnostics(const char* uri, LspDiagnostic* diags, int count) {
    static char buf[LSP_BUF_SIZE];
    static char uri_escaped[65536];
    static char msg_escaped[65536];

    json_escape(uri, uri_escaped, (int)sizeof(uri_escaped));

    /* Start building the JSON */
    int pos = 0;
    pos += snprintf(buf + pos, (int)sizeof(buf) - pos,
        "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/publishDiagnostics\","
        "\"params\":{\"uri\":\"%s\",\"diagnostics\":[",
        uri_escaped);

    for (int i = 0; i < count && pos < (int)sizeof(buf) - 512; i++) {
        if (i > 0) {
            buf[pos++] = ',';
        }
        json_escape(diags[i].message, msg_escaped, (int)sizeof(msg_escaped));
        pos += snprintf(buf + pos, (int)sizeof(buf) - pos,
            "{"
              "\"range\":{"
                "\"start\":{\"line\":%d,\"character\":%d},"
                "\"end\":{\"line\":%d,\"character\":%d}"
              "},"
              "\"severity\":1,"
              "\"source\":\"spectra\","
              "\"message\":\"%s\""
            "}",
            diags[i].line,
            diags[i].col,
            diags[i].end_line,
            diags[i].end_col,
            msg_escaped);
    }

    if (pos < (int)sizeof(buf) - 4) {
        pos += snprintf(buf + pos, (int)sizeof(buf) - pos, "]}}");
    }

    lsp_send(buf);
}

/* Build a completion response */
static void send_completion_response(long id) {
    static char buf[LSP_BUF_SIZE];
    int pos = 0;

    pos += snprintf(buf + pos, (int)sizeof(buf) - pos,
        "{\"jsonrpc\":\"2.0\",\"id\":%ld,\"result\":{\"isIncomplete\":false,\"items\":[",
        id);

    int first = 1;

    /* Keywords */
    for (int i = 0; s_keywords[i]; i++) {
        if (!first) { buf[pos++] = ','; }
        first = 0;
        pos += snprintf(buf + pos, (int)sizeof(buf) - pos,
            "{\"label\":\"%s\",\"kind\":14}", /* 14 = Keyword */
            s_keywords[i]);
    }

    /* Builtins */
    for (int i = 0; s_builtins[i]; i++) {
        if (!first) { buf[pos++] = ','; }
        first = 0;
        pos += snprintf(buf + pos, (int)sizeof(buf) - pos,
            "{\"label\":\"%s\",\"kind\":3}", /* 3 = Function */
            s_builtins[i]);
    }

    if (pos < (int)sizeof(buf) - 4) {
        pos += snprintf(buf + pos, (int)sizeof(buf) - pos, "]}}");
    }

    lsp_send(buf);
}

/* Build an error response */
static void send_error_response(long id, int code, const char* msg) {
    static char buf[512];
    static char escaped[256];
    json_escape(msg, escaped, (int)sizeof(escaped));
    snprintf(buf, sizeof(buf),
        "{\"jsonrpc\":\"2.0\",\"id\":%ld,\"error\":{\"code\":%d,\"message\":\"%s\"}}",
        id, code, escaped);
    lsp_send(buf);
}

/* =========================================================
 * Document store (simple single-document cache)
 * ========================================================= */

#define MAX_URI_LEN   65536

typedef struct {
    char  uri[MAX_URI_LEN];
    char* text;        /* heap-allocated source text */
    int   text_cap;
} LspDocument;

#define MAX_OPEN_DOCS  16

static LspDocument s_docs[MAX_OPEN_DOCS];
static int         s_doc_count = 0;

static LspDocument* doc_find(const char* uri) {
    for (int i = 0; i < s_doc_count; i++) {
        if (strcmp(s_docs[i].uri, uri) == 0) return &s_docs[i];
    }
    return NULL;
}

static LspDocument* doc_open(const char* uri, const char* text) {
    /* Reuse existing slot if open */
    LspDocument* d = doc_find(uri);
    if (!d) {
        if (s_doc_count >= MAX_OPEN_DOCS) return NULL;
        d = &s_docs[s_doc_count++];
        strncpy(d->uri, uri, MAX_URI_LEN - 1);
        d->uri[MAX_URI_LEN - 1] = '\0';
        d->text = NULL;
        d->text_cap = 0;
    }
    int len = (int)strlen(text);
    if (len + 1 > d->text_cap) {
        free(d->text);
        d->text_cap = len + 1 + 4096;
        d->text = (char*)malloc((size_t)d->text_cap);
        if (!d->text) { d->text_cap = 0; return NULL; }
    }
    memcpy(d->text, text, (size_t)len + 1);
    return d;
}

static void doc_close(const char* uri) {
    for (int i = 0; i < s_doc_count; i++) {
        if (strcmp(s_docs[i].uri, uri) == 0) {
            free(s_docs[i].text);
            /* Shift remaining entries down */
            for (int j = i; j < s_doc_count - 1; j++)
                s_docs[j] = s_docs[j + 1];
            s_doc_count--;
            return;
        }
    }
}

/* =========================================================
 * Parse and diagnose a document
 * ========================================================= */

static void diagnose_document(const char* uri, const char* text) {
    LspDiagnostic diags[LSP_MAX_DIAGS];
    int count = collect_diagnostics(text, diags, LSP_MAX_DIAGS);
    send_diagnostics(uri, diags, count);
}

/* =========================================================
 * Builtin hover table — ~20 key SPECTRA builtins
 * ========================================================= */

typedef struct {
    const char* name;
    const char* markdown;   /* full markdown hover string */
} BuiltinHover;

static const BuiltinHover s_builtin_hover[] = {
    { "gaussian",      "**gaussian**(center, spread)\n\nReturns a Gaussian (normal) probability wave Specton centred at `center` with standard deviation `spread`." },
    { "sqrt",          "**sqrt**(x)\n\nReturns the square root of `x`." },
    { "sin",           "**sin**(x)\n\nReturns the sine of `x` (radians)." },
    { "cos",           "**cos**(x)\n\nReturns the cosine of `x` (radians)." },
    { "tan",           "**tan**(x)\n\nReturns the tangent of `x` (radians)." },
    { "map",           "**map**(func, iterable)\n\nApplies `func` to every element of `iterable` and returns a new list." },
    { "filter",        "**filter**(func, iterable)\n\nReturns a list of elements from `iterable` for which `func` returns true." },
    { "reduce",        "**reduce**(func, iterable)\n\nFolds `iterable` left-to-right using binary `func`, returning the accumulated result." },
    { "sorted",        "**sorted**(iterable [, key])\n\nReturns a new sorted list from `iterable`. Optional `key` function selects the comparison value." },
    { "zip",           "**zip**(a, b)\n\nReturns a list of `[a[i], b[i]]` pairs, stopping at the shorter sequence." },
    { "enumerate",     "**enumerate**(iterable [, start])\n\nReturns a list of `[index, value]` pairs. `start` defaults to 0." },
    { "flatten",       "**flatten**(nested_list)\n\nRecursively flattens a nested list into a single flat list." },
    { "sum",           "**sum**(iterable)\n\nReturns the arithmetic sum of all elements in `iterable`." },
    { "any",           "**any**(iterable)\n\nReturns `true` if at least one element of `iterable` is truthy." },
    { "all",           "**all**(iterable)\n\nReturns `true` if every element of `iterable` is truthy." },
    { "wave_from_dict","**wave_from_dict**(dict)\n\nConstructs a wave Specton from a dict mapping state labels to weights." },
    { "discrete",      "**discrete**(values, weights)\n\nReturns a discrete-distribution wave Specton over the given values and weights." },
    { "StringBuilder", "**StringBuilder**()\n\nCreates a mutable string builder. Methods: `.append(s)`, `.append_line(s)`, `.build()`, `.clear()`, `.len()`." },
    { "zeros",         "**zeros**(n)\n\nReturns a list of `n` zeros." },
    { "ones",          "**ones**(n)\n\nReturns a list of `n` ones." },
    { "observe",       "**observe**(specton)\n\nCollapses a wave Specton by sampling one state according to its weights. Returns the observed state value." },
    { "print",         "**print**(...args)\n\nPrints arguments to stdout, space-separated, followed by a newline." },
    { "len",           "**len**(x)\n\nReturns the number of elements in a list, string, or dict." },
    { "range",         "**range**(stop)  /  **range**(start, stop [, step])\n\nReturns a list of integers from `start` (default 0) up to but not including `stop`." },
    { "abs",           "**abs**(x)\n\nReturns the absolute value of `x`." },
    { "round",         "**round**(x [, ndigits])\n\nRounds `x` to `ndigits` decimal places (default 0)." },
    { "min",           "**min**(a, b)  /  **min**(iterable)\n\nReturns the smallest value." },
    { "max",           "**max**(a, b)  /  **max**(iterable)\n\nReturns the largest value." },
    { NULL, NULL }
};

/* =========================================================
 * Word extraction at (line, character) in source text
 *
 * Splits source into lines (0-based), then walks backward and
 * forward from `character` to find word boundaries.
 * Word characters: alphanumeric + '_'.
 * Returns 1 on success, 0 if out of bounds.
 * ========================================================= */

static int extract_word_at(const char* source, int line, int character,
                            char* word_out, int word_max) {
    word_out[0] = '\0';
    if (!source || line < 0 || character < 0) return 0;

    /* Walk to the target line (0-based) */
    const char* p = source;
    for (int l = 0; l < line; l++) {
        p = strchr(p, '\n');
        if (!p) return 0;
        p++;   /* skip the '\n' */
    }

    /* p now points at the start of the target line.
     * Find the end of this line. */
    const char* line_end = strchr(p, '\n');
    int line_len = line_end ? (int)(line_end - p) : (int)strlen(p);

    if (character > line_len) return 0;

    /* Walk backward from character to find word start */
    int start = character;
    while (start > 0 && (isalnum((unsigned char)p[start - 1]) || p[start - 1] == '_'))
        start--;

    /* Walk forward from character to find word end */
    int end = character;
    while (end < line_len && (isalnum((unsigned char)p[end]) || p[end] == '_'))
        end++;

    if (end <= start) return 0;  /* no word here */

    int wlen = end - start;
    if (wlen >= word_max) wlen = word_max - 1;
    memcpy(word_out, p + start, (size_t)wlen);
    word_out[wlen] = '\0';
    return 1;
}

/* =========================================================
 * AST walker — collect func defs and top-level assignments
 * ========================================================= */

typedef struct {
    char  name[64];
    int   line;          /* 0-based line of definition */
    char  params[256];   /* parameter list string, e.g. "x: int, y: float" */
    char  ret_type[64];  /* return type hint, "" if none */
    char  docstring[512];
    int   is_func;       /* 1 = function def, 0 = variable */
} LspSymbol;

#define MAX_LSP_SYMBOLS 256

typedef struct {
    LspSymbol items[MAX_LSP_SYMBOLS];
    int        count;
} LspSymbolTable;

static void lsp_collect_symbols(ASTNode* program, LspSymbolTable* tbl) {
    tbl->count = 0;
    if (!program || program->kind != ND_PROGRAM) return;

    for (int i = 0; i < program->as.program.stmts.count; i++) {
        ASTNode* node = program->as.program.stmts.items[i];
        if (!node) continue;

        if (node->kind == ND_FUNC_DEF) {
            if (tbl->count >= MAX_LSP_SYMBOLS) break;
            LspSymbol* s = &tbl->items[tbl->count++];
            strncpy(s->name, node->as.func_def.name, 63);
            s->name[63] = '\0';
            s->line    = node->line > 0 ? node->line - 1 : 0;  /* 1-based -> 0-based */
            s->is_func = 1;
            s->docstring[0] = '\0';

            /* Build param list string with type annotations if available */
            int pl = 0;
            for (int pi = 0; pi < node->as.func_def.params.count; pi++) {
                ASTNode* param = node->as.func_def.params.items[pi];
                if (!param) continue;
                const char* pname = param->as.param.name;
                if (pi > 0 && pl < (int)sizeof(s->params) - 3) {
                    s->params[pl++] = ',';
                    s->params[pl++] = ' ';
                }
                int plen = (int)strlen(pname);
                if (pl + plen < (int)sizeof(s->params) - 1) {
                    memcpy(s->params + pl, pname, (size_t)plen);
                    pl += plen;
                }
                /* Include type annotation if present */
                if (param->as.param.has_type && param->as.param.type_annot.name[0] != '\0') {
                    const char* tname = param->as.param.type_annot.name;
                    int tlen = (int)strlen(tname);
                    if (pl + 2 + tlen < (int)sizeof(s->params) - 1) {
                        s->params[pl++] = ':';
                        s->params[pl++] = ' ';
                        memcpy(s->params + pl, tname, (size_t)tlen);
                        pl += tlen;
                    }
                }
            }
            s->params[pl] = '\0';
            /* Capture return type */
            s->ret_type[0] = '\0';
            if (node->as.func_def.ret_type.name[0] != '\0') {
                strncpy(s->ret_type, node->as.func_def.ret_type.name,
                        sizeof(s->ret_type) - 1);
                s->ret_type[sizeof(s->ret_type) - 1] = '\0';
            }

            /* Extract docstring: first body stmt = ND_EXPR_STMT(ND_STR_LIT) */
            if (node->as.func_def.body.count > 0) {
                ASTNode* first = node->as.func_def.body.items[0];
                if (first && first->kind == ND_EXPR_STMT &&
                    first->as.expr_stmt.expr &&
                    first->as.expr_stmt.expr->kind == ND_STR_LIT &&
                    first->as.expr_stmt.expr->as.str_lit.value) {
                    strncpy(s->docstring,
                            first->as.expr_stmt.expr->as.str_lit.value,
                            sizeof(s->docstring) - 1);
                    s->docstring[sizeof(s->docstring) - 1] = '\0';
                }
            }
        } else if (node->kind == ND_ASSIGN &&
                   node->as.assign.target &&
                   node->as.assign.target->kind == ND_IDENT) {
            if (tbl->count >= MAX_LSP_SYMBOLS) break;
            LspSymbol* s = &tbl->items[tbl->count++];
            strncpy(s->name, node->as.assign.target->as.ident.name, 63);
            s->name[63] = '\0';
            s->line      = node->line > 0 ? node->line - 1 : 0;
            s->is_func   = 0;
            s->params[0] = '\0';
            s->docstring[0] = '\0';
        }
    }
}

/* =========================================================
 * Helper: extract uri + position from hover/definition request
 * ========================================================= */

static int lsp_extract_uri_and_pos(const char* json,
                                   char* uri, int uri_max,
                                   long* out_line, long* out_char) {
    const char* params  = strstr(json, "\"params\"");
    if (!params) return 0;
    const char* td      = strstr(params, "\"textDocument\"");
    if (!td) return 0;
    const char* td_obj  = strchr(td + 14, '{');
    if (!td_obj) return 0;
    json_get_string(td_obj, "uri", uri, uri_max);

    const char* pos = strstr(params, "\"position\"");
    if (!pos) return 0;
    const char* pos_obj = strchr(pos + 10, '{');
    if (!pos_obj) return 0;
    json_get_int(pos_obj, "line",      out_line);
    json_get_int(pos_obj, "character", out_char);
    return 1;
}

/* =========================================================
 * textDocument/hover handler
 * ========================================================= */

static void handle_hover(const char* json, long id) {
    static char buf[LSP_BUF_SIZE];
    static char hover_md[65536];
    static char escaped_md[65536];
    char uri[MAX_URI_LEN];
    long hover_line, hover_char;
    char word[128];
    int bi, si;
    LspDocument* doc;
    LspSymbolTable tbl;
    Lexer* lex2;
    Parser* parser2;
    ASTNode* program2;

    memset(uri, 0, sizeof(uri));
    hover_line = 0; hover_char = 0;
    memset(word, 0, sizeof(word));

#define HOVER_NULL() do { \
    snprintf(buf, sizeof(buf), \
        "{\"jsonrpc\":\"2.0\",\"id\":%ld,\"result\":null}", id); \
    lsp_send(buf); return; } while(0)

    if (!lsp_extract_uri_and_pos(json, uri, (int)sizeof(uri),
                                 &hover_line, &hover_char)) HOVER_NULL();

    doc = doc_find(uri);
    if (!doc || !doc->text) HOVER_NULL();

    if (!extract_word_at(doc->text, (int)hover_line, (int)hover_char,
                         word, (int)sizeof(word)) || word[0] == '\0') HOVER_NULL();

    /* 1. Check builtin hover table */
    for (bi = 0; s_builtin_hover[bi].name; bi++) {
        if (strcmp(s_builtin_hover[bi].name, word) == 0) {
            json_escape(s_builtin_hover[bi].markdown,
                        escaped_md, (int)sizeof(escaped_md));
            snprintf(buf, sizeof(buf),
                "{\"jsonrpc\":\"2.0\",\"id\":%ld,"
                "\"result\":{\"contents\":{\"kind\":\"markdown\","
                "\"value\":\"%s\"}}}",
                id, escaped_md);
            lsp_send(buf);
            return;
        }
    }

    /* 2. Parse the document and walk AST for user-defined symbols */
    lex2 = lexer_new(doc->text);
    if (!lexer_tokenize(lex2)) { lexer_free(lex2); HOVER_NULL(); }
    parser2 = parser_new(lex2->tokens, lex2->tok_count);
    program2 = parser_parse(parser2);
    if (!program2) {
        parser_free(parser2); lexer_free(lex2); HOVER_NULL();
    }

    lsp_collect_symbols(program2, &tbl);
    node_free(program2);
    parser_free(parser2);
    lexer_free(lex2);

    for (si = 0; si < tbl.count; si++) {
        LspSymbol* s = &tbl.items[si];
        if (strcmp(s->name, word) != 0) continue;

        if (s->is_func) {
            /* Include return type annotation in hover if available */
            char ret_suffix[80] = "";
            if (s->ret_type[0] != '\0')
                snprintf(ret_suffix, sizeof(ret_suffix), " -> %s", s->ret_type);
            if (s->docstring[0]) {
                snprintf(hover_md, sizeof(hover_md),
                         "**%s**(%s)%s\\n\\n%s",
                         s->name, s->params, ret_suffix, s->docstring);
            } else {
                snprintf(hover_md, sizeof(hover_md),
                         "**%s**(%s)%s", s->name, s->params, ret_suffix);
            }
        } else {
            snprintf(hover_md, sizeof(hover_md),
                     "**%s** *(variable)*", s->name);
        }

        json_escape(hover_md, escaped_md, (int)sizeof(escaped_md));
        snprintf(buf, sizeof(buf),
            "{\"jsonrpc\":\"2.0\",\"id\":%ld,"
            "\"result\":{\"contents\":{\"kind\":\"markdown\","
            "\"value\":\"%s\"}}}",
            id, escaped_md);
        lsp_send(buf);
        return;
    }

    HOVER_NULL();
#undef HOVER_NULL
}

/* =========================================================
 * textDocument/definition handler
 * ========================================================= */

static void handle_definition(const char* json, long id) {
    static char buf[LSP_BUF_SIZE];
    static char uri_escaped[65536];
    char uri[MAX_URI_LEN];
    long def_line, def_char;
    char word[128];
    int si;
    LspDocument* doc;
    LspSymbolTable tbl;
    Lexer* lex3;
    Parser* parser3;
    ASTNode* program3;

    memset(uri, 0, sizeof(uri));
    def_line = 0; def_char = 0;
    memset(word, 0, sizeof(word));

#define DEF_NULL() do { \
    snprintf(buf, sizeof(buf), \
        "{\"jsonrpc\":\"2.0\",\"id\":%ld,\"result\":null}", id); \
    lsp_send(buf); return; } while(0)

    if (!lsp_extract_uri_and_pos(json, uri, (int)sizeof(uri),
                                 &def_line, &def_char)) DEF_NULL();

    doc = doc_find(uri);
    if (!doc || !doc->text) DEF_NULL();

    if (!extract_word_at(doc->text, (int)def_line, (int)def_char,
                         word, (int)sizeof(word)) || word[0] == '\0') DEF_NULL();

    /* Parse the document */
    lex3 = lexer_new(doc->text);
    if (!lexer_tokenize(lex3)) { lexer_free(lex3); DEF_NULL(); }
    parser3 = parser_new(lex3->tokens, lex3->tok_count);
    program3 = parser_parse(parser3);
    if (!program3) {
        parser_free(parser3); lexer_free(lex3); DEF_NULL();
    }

    lsp_collect_symbols(program3, &tbl);
    node_free(program3);
    parser_free(parser3);
    lexer_free(lex3);

    for (si = 0; si < tbl.count; si++) {
        LspSymbol* s = &tbl.items[si];
        if (strcmp(s->name, word) != 0) continue;

        json_escape(uri, uri_escaped, (int)sizeof(uri_escaped));
        snprintf(buf, sizeof(buf),
            "{\"jsonrpc\":\"2.0\",\"id\":%ld,"
            "\"result\":{"
              "\"uri\":\"%s\","
              "\"range\":{"
                "\"start\":{\"line\":%d,\"character\":0},"
                "\"end\":{\"line\":%d,\"character\":0}"
              "}"
            "}}",
            id, uri_escaped, s->line, s->line);
        lsp_send(buf);
        return;
    }

    DEF_NULL();
#undef DEF_NULL
}

/* =========================================================
 * Message dispatch
 * ========================================================= */

static int s_shutdown = 0;  /* set by shutdown request */

static void handle_message(const char* json) {
    char method[128] = {0};
    long id = -2;   /* -2 = not present (notification) */
    char uri[MAX_URI_LEN] = {0};
    static char text_buf[LSP_READ_BUF];

    json_get_method(json, method, (int)sizeof(method));
    json_get_int(json, "id", &id);

    if (strcmp(method, "initialize") == 0) {
        send_initialize_response(id);
        return;
    }

    if (strcmp(method, "initialized") == 0) {
        /* Notification — no response */
        return;
    }

    if (strcmp(method, "shutdown") == 0) {
        s_shutdown = 1;
        send_null_response(id);
        return;
    }

    if (strcmp(method, "exit") == 0) {
        exit(s_shutdown ? 0 : 1);
    }

    if (strcmp(method, "$/cancelRequest") == 0) {
        return;  /* ignored */
    }

    /* textDocument/didOpen */
    if (strcmp(method, "textDocument/didOpen") == 0) {
        /* params.textDocument.uri and params.textDocument.text */
        const char* params = strstr(json, "\"params\"");
        if (!params) return;
        /* Find textDocument object */
        const char* td = strstr(params, "\"textDocument\"");
        if (!td) return;
        const char* td_obj = strchr(td + 14, '{');
        if (!td_obj) return;

        json_get_string(td_obj, "uri", uri, (int)sizeof(uri));
        text_buf[0] = '\0';
        json_get_string(td_obj, "text", text_buf, LSP_READ_BUF);

        if (uri[0]) {
            doc_open(uri, text_buf);
            diagnose_document(uri, text_buf);
        }
        return;
    }

    /* textDocument/didChange */
    if (strcmp(method, "textDocument/didChange") == 0) {
        const char* params = strstr(json, "\"params\"");
        if (!params) return;
        const char* td = strstr(params, "\"textDocument\"");
        if (!td) return;
        const char* td_obj = strchr(td + 14, '{');
        if (!td_obj) return;

        json_get_string(td_obj, "uri", uri, (int)sizeof(uri));
        text_buf[0] = '\0';
        json_get_change_text(params, text_buf, LSP_READ_BUF);

        if (uri[0] && text_buf[0]) {
            doc_open(uri, text_buf);
            diagnose_document(uri, text_buf);
        }
        return;
    }

    /* textDocument/didClose */
    if (strcmp(method, "textDocument/didClose") == 0) {
        const char* params = strstr(json, "\"params\"");
        if (!params) return;
        const char* td = strstr(params, "\"textDocument\"");
        if (!td) return;
        const char* td_obj = strchr(td + 14, '{');
        if (!td_obj) return;
        json_get_string(td_obj, "uri", uri, (int)sizeof(uri));
        if (uri[0]) {
            doc_close(uri);
            /* Clear diagnostics for closed file */
            LspDiagnostic empty[1];
            send_diagnostics(uri, empty, 0);
        }
        return;
    }

    /* textDocument/completion */
    if (strcmp(method, "textDocument/completion") == 0) {
        send_completion_response(id);
        return;
    }

    /* textDocument/hover */
    if (strcmp(method, "textDocument/hover") == 0) {
        handle_hover(json, id);
        return;
    }

    /* textDocument/definition */
    if (strcmp(method, "textDocument/definition") == 0) {
        handle_definition(json, id);
        return;
    }

    /* Unknown method with an id — send method-not-found */
    if (id != -2) {
        send_error_response(id, -32601, "Method not found");
    }
    /* Unknown notifications are silently ignored */
}

/* =========================================================
 * lsp_run — main server loop
 * ========================================================= */

void lsp_run(void) {
#ifdef _WIN32
    /* Switch stdin/stdout to binary mode to avoid CRLF translation */
    _setmode(_fileno(stdin),  _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
#endif

    /* Initialize document store */
    memset(s_docs, 0, sizeof(s_docs));
    s_doc_count = 0;
    s_shutdown  = 0;

    for (;;) {
        char* msg = lsp_read_message();
        if (!msg) {
            /* EOF — client closed connection */
            break;
        }
        handle_message(msg);
        free(msg);
    }
}
