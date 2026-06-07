/* repl.c — interactive Read-Eval-Print Loop for SPECTRA
 *
 * Enhancements (B.6):
 *   - Command history: up to 100 entries, persisted to
 *     %APPDATA%\spectra\history.txt
 *   - Special dot-commands: .help .exit .quit .clear .history .load <file>
 *   - Multi-line input via ':' or '\' continuation and blank-line/indent-0 close
 *   - Better error display (errors printed, REPL continues)
 */
#include "repl.h"
#include "lexer.h"
#include "parser.h"
#include "env.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <sys/stat.h>

#ifdef _WIN32
#  include <direct.h>   /* _mkdir */
#  define MKDIR(p) _mkdir(p)
#else
#  include <unistd.h>
#  define MKDIR(p) mkdir((p), 0755)
#endif

#define REPL_LINE_MAX     4096
#define REPL_BUF_MAX      65536
#define HISTORY_MAX       100

/* =========================================================
 * In-memory ring-buffer history
 * ========================================================= */

static char  s_history[HISTORY_MAX][REPL_LINE_MAX];
static int   s_hist_count  = 0;   /* number of valid entries */
static int   s_hist_start  = 0;   /* ring-buffer head index   */

/* Append one entry to the ring buffer (oldest entry overwritten when full) */
static void history_push(const char* line) {
    if (!line || line[0] == '\0') return;
    /* Avoid consecutive duplicates */
    if (s_hist_count > 0) {
        int last = (s_hist_start + s_hist_count - 1) % HISTORY_MAX;
        if (strcmp(s_history[last], line) == 0) return;
    }
    int idx = (s_hist_start + s_hist_count) % HISTORY_MAX;
    strncpy(s_history[idx], line, REPL_LINE_MAX - 1);
    s_history[idx][REPL_LINE_MAX - 1] = '\0';
    if (s_hist_count < HISTORY_MAX)
        s_hist_count++;
    else
        s_hist_start = (s_hist_start + 1) % HISTORY_MAX;
}

/* Return the N-th newest entry (0 = newest, 1 = second newest, …).
 * Returns NULL when idx is out of range. */
static const char* history_get(int n) {
    if (n < 0 || n >= s_hist_count) return NULL;
    int idx = (s_hist_start + s_hist_count - 1 - n) % HISTORY_MAX;
    return s_history[idx];
}

/* =========================================================
 * History persistence
 * ========================================================= */

static void history_path(char* out, size_t outsz) {
    const char* appdata = getenv("APPDATA");
    if (!appdata || !appdata[0]) appdata = ".";
    snprintf(out, outsz, "%s\\spectra\\history.txt", appdata);
}

static void history_ensure_dir(void) {
    const char* appdata = getenv("APPDATA");
    if (!appdata || !appdata[0]) return;
    char dir[512];
    snprintf(dir, sizeof(dir), "%s\\spectra", appdata);
    MKDIR(dir);   /* ignore error — dir may already exist */
}

static void history_load(void) {
    char path[512];
    history_path(path, sizeof(path));
    FILE* f = fopen(path, "r");
    if (!f) return;
    char line[REPL_LINE_MAX];
    while (fgets(line, sizeof(line), f)) {
        /* strip trailing newline */
        size_t len = strlen(line);
        while (len > 0 && (line[len-1] == '\n' || line[len-1] == '\r'))
            line[--len] = '\0';
        if (len > 0) history_push(line);
    }
    fclose(f);
}

static void history_save(void) {
    if (s_hist_count == 0) return;
    history_ensure_dir();
    char path[512];
    history_path(path, sizeof(path));
    FILE* f = fopen(path, "w");
    if (!f) return;
    /* write oldest first */
    for (int i = 0; i < s_hist_count; i++) {
        int idx = (s_hist_start + i) % HISTORY_MAX;
        fprintf(f, "%s\n", s_history[idx]);
    }
    fclose(f);
}

/* =========================================================
 * Small helpers
 * ========================================================= */

static void trim_newline(char* s) {
    size_t len = strlen(s);
    while (len > 0 && (s[len-1] == '\n' || s[len-1] == '\r'))
        s[--len] = '\0';
}

/* Return 1 if the last non-whitespace char of `s` is `ch` */
static int ends_with_char(const char* s, char ch) {
    size_t len = strlen(s);
    while (len > 0 && (s[len-1] == ' ' || s[len-1] == '\t')) --len;
    return len > 0 && s[len-1] == ch;
}

/* Count leading whitespace columns (tabs = 1 col each for simplicity) */
static int leading_spaces(const char* s) {
    int n = 0;
    while (*s == ' ' || *s == '\t') { n++; s++; }
    return n;
}

/* =========================================================
 * Help text
 * ========================================================= */

static void repl_print_help(void) {
    printf("SPECTRA REPL — dot-commands:\n");
    printf("  .help              Show this help\n");
    printf("  .exit / .quit      Exit the REPL\n");
    printf("  .clear             Clear the screen\n");
    printf("  .history           Show recent 20 history entries\n");
    printf("  .load <file>       Load and execute a .sp file\n");
    printf("  vars               Dump current global variables\n");
    printf("\nLegacy commands also work: exit  quit  help  vars\n");
    printf("\nBuilt-in functions:\n");
    printf("  print(x)           Print value\n");
    printf("  println(x)         Print value with newline\n");
    printf("  len(x)             Length of list/string\n");
    printf("  range(n)/range(a,b)  Integer range\n");
    printf("  str(x)             Convert to string\n");
    printf("  int(x)             Convert to integer\n");
    printf("  float(x)           Convert to float\n");
    printf("  type(x)            Get type name\n");
    printf("  abs(x)             Absolute value\n");
    printf("  list(...)          Create list\n");
    printf("\nAvailable modules (use 'import <name>'):\n");
    printf("  math     sin,cos,tan,log,sqrt,floor,ceil,abs,pow,pi,e,inf,...\n");
    printf("  random   random,randint,choice,shuffle,seed,sample\n");
    printf("  os       read,write,exists,getcwd,listdir,time,sleep,run,...\n");
    printf("  json     parse,stringify,load,save\n");
    printf("  http     get,post\n");
    printf("  io       read,write,append,lines,exists\n");
    printf("  neural   create,train,forward,predict,summary,mse\n");
    printf("  cortex   post,register,send,feed,unread\n");
    printf("  federation broadcast,respond,consensus,inbox\n");
    printf("\nMulti-line: end a line with ':' or '\\' to continue; blank line closes block.\n");
    printf("String methods:  .upper .lower .strip .split .join .find .replace\n");
    printf("                 .repeat .count .reverse .is_digit .is_alpha .sub\n");
    printf("List methods:    .append .pop .sort .map .filter .reduce .any .all\n");
    printf("                 .zip .enumerate .flatten .sum .min .max .reverse\n");
}

/* =========================================================
 * Execute a buffer of SPECTRA source in the given interpreter.
 * Errors are printed but do not exit.
 * ========================================================= */
static void repl_exec_source(Interpreter* interp, const char* src) {
    Lexer* lex = lexer_new(src);
    if (!lexer_tokenize(lex)) {
        fprintf(stderr, "[SPECTRA] Lex error: %s\n", lex->error_msg);
        lexer_free(lex);
        return;
    }

    Parser* parser = parser_new(lex->tokens, lex->tok_count);
    ASTNode* program = parser_parse(parser);
    if (!program || parser->had_error) {
        if (parser->error_count > 0) {
            for (int ei = 0; ei < parser->error_count; ei++)
                fprintf(stderr, "[SPECTRA] Parse error: %s\n", parser->error_msgs[ei]);
        } else {
            fprintf(stderr, "[SPECTRA] Parse error: %s\n", parser->error_msg);
        }
        parser_free(parser);
        lexer_free(lex);
        return;
    }

    /* Auto-print a single expression statement */
    int auto_print = 0;
    ASTNode* single_expr = NULL;
    if (program->as.program.stmts.count == 1) {
        ASTNode* stmt = program->as.program.stmts.items[0];
        if (stmt->kind == ND_EXPR_STMT) {
            auto_print = 1;
            single_expr = stmt->as.expr_stmt.expr;
        }
    }

    interp->signal      = SIG_NONE;
    interp->error_msg[0] = '\0';
    interp->error_line  = 0;

    if (auto_print && single_expr) {
        Value* result = interp_eval(interp, single_expr);
        if (interp->signal == SIG_ERROR) {
            fprintf(stderr, "[SPECTRA] Error: %s\n", interp->error_msg);
            interp->signal      = SIG_NONE;
            interp->error_msg[0] = '\0';
        } else if (result && result->type != VAL_NULL) {
            val_println(result);
        }
        if (result) val_release(result);
    } else {
        int ok = interp_run(interp, program);
        if (!ok) {
            fprintf(stderr, "[SPECTRA] Error at line %d: %s\n",
                    interp->error_line, interp->error_msg);
            interp->signal      = SIG_NONE;
            interp->error_msg[0] = '\0';
        }
    }

    parser_free(parser);
    lexer_free(lex);
    node_free(program);
}

/* =========================================================
 * .load <file>  — load and execute a .sp file
 * ========================================================= */
static void repl_load_file(Interpreter* interp, const char* filename) {
    FILE* f = fopen(filename, "r");
    if (!f) {
        fprintf(stderr, "[SPECTRA] .load: cannot open '%s'\n", filename);
        return;
    }
    fseek(f, 0, SEEK_END);
    long fsz = ftell(f);
    rewind(f);
    if (fsz <= 0) { fclose(f); return; }
    char* src = (char*)malloc((size_t)fsz + 1);
    if (!src) { fclose(f); fprintf(stderr, "[SPECTRA] .load: out of memory\n"); return; }
    size_t rd = fread(src, 1, (size_t)fsz, f);
    fclose(f);
    src[rd] = '\0';
    printf("[SPECTRA] Loading '%s' (%lu bytes)...\n", filename, (unsigned long)rd);
    repl_exec_source(interp, src);
    free(src);
}

/* =========================================================
 * repl_run
 * ========================================================= */

void repl_run(void) {
    printf("SPECTRA v0.1.0  |  type '.exit' or Ctrl+C to quit  |  type '.help' for commands\n");

    /* Load history from disk */
    history_load();

    Interpreter* interp = interp_new();

    char* buf = (char*)malloc(REPL_BUF_MAX);
    if (!buf) {
        fprintf(stderr, "[SPECTRA] out of memory\n");
        interp_free(interp);
        return;
    }

    char line[REPL_LINE_MAX];

    for (;;) {
        /* Reset accumulation buffer */
        buf[0] = '\0';
        int buf_len = 0;
        int multiline = 0;
        int indent_depth = 0;

        /* Primary prompt */
        printf(">>> ");
        fflush(stdout);

        if (!fgets(line, sizeof(line), stdin)) {
            printf("\n");
            break;
        }
        trim_newline(line);

        /* Blank line at the top level: skip */
        if (line[0] == '\0') continue;

        /* ---- Dot-commands ---- */
        if (line[0] == '.') {
            /* .exit / .quit */
            if (strcmp(line, ".exit") == 0 || strcmp(line, ".quit") == 0)
                break;

            /* .help */
            if (strcmp(line, ".help") == 0) {
                repl_print_help();
                continue;
            }

            /* .clear */
            if (strcmp(line, ".clear") == 0) {
                for (int ci = 0; ci < 40; ci++) printf("\n");
                continue;
            }

            /* .history */
            if (strcmp(line, ".history") == 0) {
                int show = s_hist_count < 20 ? s_hist_count : 20;
                printf("Recent history (%d entries):\n", show);
                for (int hi = show - 1; hi >= 0; hi--) {
                    const char* he = history_get(hi);
                    if (he) printf("  %3d  %s\n", hi + 1, he);
                }
                continue;
            }

            /* .load <file> */
            if (strncmp(line, ".load", 5) == 0 && (line[5] == ' ' || line[5] == '\t')) {
                const char* fname = line + 6;
                while (*fname == ' ' || *fname == '\t') fname++;
                if (*fname) repl_load_file(interp, fname);
                else fprintf(stderr, "[SPECTRA] .load: missing filename\n");
                continue;
            }

            fprintf(stderr, "[SPECTRA] Unknown command '%s'. Type '.help' for list.\n", line);
            continue;
        }

        /* ---- Legacy bare commands ---- */
        if (strcmp(line, "exit") == 0 || strcmp(line, "quit") == 0)
            break;

        if (strcmp(line, "help") == 0 || strcmp(line, "help()") == 0) {
            repl_print_help();
            continue;
        }

        if (strcmp(line, "vars") == 0 || strcmp(line, "vars()") == 0) {
            env_dump(interp->globals);
            continue;
        }

        /* Record input start for history (will add completed buffer later) */
        char hist_first_line[REPL_LINE_MAX];
        strncpy(hist_first_line, line, REPL_LINE_MAX - 1);
        hist_first_line[REPL_LINE_MAX - 1] = '\0';

        /* Append first line to buffer */
        buf_len += snprintf(buf + buf_len, REPL_BUF_MAX - buf_len, "%s\n", line);

        /* Detect multi-line: line ends with ':' or '\' */
        if (ends_with_char(line, ':') || ends_with_char(line, '\\')) {
            multiline = 1;
            indent_depth = 1;
        }

        /* Multi-line collection loop */
        while (multiline) {
            printf("...  ");
            fflush(stdout);

            if (!fgets(line, sizeof(line), stdin)) {
                printf("\n");
                multiline = 0;
                break;
            }
            trim_newline(line);

            /* Blank line → decrement depth; close when depth == 0 */
            if (line[0] == '\0') {
                indent_depth--;
                if (indent_depth <= 0) {
                    multiline = 0;
                    break;
                }
                buf_len += snprintf(buf + buf_len, REPL_BUF_MAX - buf_len, "\n");
                continue;
            }

            /* Check indent: if leading spaces == 0 and NOT a continuation line,
             * the block has closed (Python-style indent-0 closes) */
            int ls = leading_spaces(line);
            if (ls == 0 && !ends_with_char(line, ':') && !ends_with_char(line, '\\')) {
                /* This non-indented line closes the block but is still part of
                 * the program (e.g. a statement after an if-block). */
                indent_depth = 0;
                multiline = 0;
                buf_len += snprintf(buf + buf_len, REPL_BUF_MAX - buf_len, "%s\n", line);
                break;
            }

            /* Nested block opener increments depth */
            if (ends_with_char(line, ':') || ends_with_char(line, '\\'))
                indent_depth++;

            buf_len += snprintf(buf + buf_len, REPL_BUF_MAX - buf_len, "%s\n", line);
            if (buf_len >= REPL_BUF_MAX - 2) {
                fprintf(stderr, "[SPECTRA] input too long\n");
                buf_len = 0;
                buf[0] = '\0';
                multiline = 0;
                break;
            }
        }

        if (buf_len == 0 || buf[0] == '\0') continue;

        /* Add to history (use the first line as the key) */
        history_push(hist_first_line);

        /* Execute */
        repl_exec_source(interp, buf);
    }

    /* Save history before exit */
    history_save();

    free(buf);
    interp_free(interp);
    interp_free_global_caches(); /* C.7: free struct/enum ctx global lists */
}
