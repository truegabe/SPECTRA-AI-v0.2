#include "parser.h"
#include "lexer.h"
#include "capability.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <stdint.h>
#include <inttypes.h>
#include <errno.h>

/* =========================================================
 * Parser lifecycle
 * ========================================================= */

Parser* parser_new(Token* tokens, int count) {
    Parser* p = (Parser*)malloc(sizeof(Parser));
    if (!p) return NULL;
    p->tokens      = tokens;
    p->count       = count;
    p->pos         = 0;
    p->had_error   = 0;
    p->error_count = 0;
    p->error_msg[0] = '\0';
    p->depth       = 0;
    return p;
}

void parser_free(Parser* p) {
    if (p) free(p);
}

/* =========================================================
 * Cursor helpers
 * ========================================================= */

static Token* peek(Parser* p, int offset) {
    int idx = p->pos + offset;
    if (idx < 0) idx = 0;
    if (idx >= p->count) idx = p->count - 1;  /* clamp to last (EOF) */
    return &p->tokens[idx];
}

static Token* advance(Parser* p) {
    Token* t = &p->tokens[p->pos];
    if (p->pos < p->count - 1) p->pos++;
    return t;
}

static int check(Parser* p, TokKind k) {
    return peek(p, 0)->kind == k;
}

static void parse_error(Parser* p, const char* fmt, ...) {
    p->had_error = 1;
    va_list ap;
    va_start(ap, fmt);
    /* Store in both error_msg (for legacy callers) and in error_msgs array */
    if (p->error_count == 0) {
        vsnprintf(p->error_msg, sizeof(p->error_msg), fmt, ap);
        va_end(ap);
        va_start(ap, fmt);
    }
    if (p->error_count < 8) {
        vsnprintf(p->error_msgs[p->error_count], 256, fmt, ap);
        p->error_count++;
    }
    va_end(ap);
}

/* Panic-mode recovery: skip tokens until NEWLINE or EOF */
static void parser_sync(Parser* p) {
    while (!check(p, TOK_NEWLINE) && !check(p, TOK_EOF) &&
           !check(p, TOK_DEDENT)) {
        advance(p);
    }
    if (check(p, TOK_NEWLINE)) advance(p);
}

static Token* expect(Parser* p, TokKind k) {
    if (!check(p, k)) {
        Token* cur = peek(p, 0);
        parse_error(p, "line %d:%d: expected token %d but got %d ('%s')",
                    cur->line, cur->col, (int)k, (int)cur->kind, cur->text);
        return NULL;
    }
    return advance(p);
}

static int match(Parser* p, TokKind k) {
    if (check(p, k)) { advance(p); return 1; }
    return 0;
}

static void skip_newlines(Parser* p) {
    while (check(p, TOK_NEWLINE)) advance(p);
}

/* =========================================================
 * Forward declarations
 * ========================================================= */

static ASTNode* parse_top_level(Parser* p);
static ASTNode* parse_import(Parser* p);
static ASTNode* parse_func(Parser* p, int dec_count, char decorators[][32], int is_method, int is_probabilistic);
static ASTNode* parse_struct(Parser* p, int dec_count, char decorators[][32]);
static NodeList parse_block(Parser* p);
/* Maximum expression/statement nesting depth.  Each level descends through the
 * full precedence chain (~15 C frames), so 3000 levels is far beyond any real
 * program yet fires well before the 128 MB stack is exhausted — turning a
 * segfault on pathologically nested input into a clean parse error. */
#define PARSE_MAX_DEPTH 3000
static ASTNode* parse_stmt(Parser* p);
static ASTNode* parse_if(Parser* p);
static ASTNode* parse_wave_if(Parser* p);
static ASTNode* parse_for(Parser* p);
static ASTNode* parse_while(Parser* p);
static ASTNode* parse_match(Parser* p);
static ASTNode* parse_try(Parser* p);
static ASTNode* parse_with(Parser* p);
static ASTNode* parse_return(Parser* p);
static ASTNode* parse_assignment_or_expr(Parser* p);
static TypeNode parse_type(Parser* p);
static ASTNode* parse_param(Parser* p);

static ASTNode* parse_agent(Parser* p);
static ASTNode* parse_reflect(Parser* p);
static ASTNode* parse_spawn(Parser* p);
static ASTNode* parse_pipe_expr(Parser* p);
static ASTNode* parse_loop(Parser* p);
static ASTNode* parse_repeat(Parser* p);
static ASTNode* parse_think(Parser* p);
static ASTNode* parse_when(Parser* p);
static ASTNode* parse_pipeline(Parser* p);
static ASTNode* parse_test_block(Parser* p);
static ASTNode* parse_object_def(Parser* p);
static ASTNode* parse_show_stmt(Parser* p);
static ASTNode* parse_enum_def(Parser* p);
static ASTNode* parse_predict_loop(Parser* p);
static ASTNode* parse_observe_block(Parser* p);

static ASTNode* parse_expr(Parser* p);
static ASTNode* parse_or_expr(Parser* p);
static ASTNode* parse_and_expr(Parser* p);
static ASTNode* parse_not_expr(Parser* p);
static ASTNode* parse_comparison(Parser* p);
static ASTNode* parse_wave_ops(Parser* p);
static ASTNode* parse_additive(Parser* p);
static ASTNode* parse_multiplicative(Parser* p);
static ASTNode* parse_power(Parser* p);
static ASTNode* parse_unary(Parser* p);
static ASTNode* parse_postfix(Parser* p);
static ASTNode* parse_primary(Parser* p);
static NodeList parse_call_args(Parser* p);
static ASTNode* parse_array_literal(Parser* p);

/* =========================================================
 * Block parsing: NEWLINE INDENT stmts DEDENT
 * ========================================================= */

static NodeList parse_block(Parser* p) {
    NodeList body;
    nodelist_init(&body);

    /* Inline body form (no NEWLINE/INDENT after `:`).  Used like:
     *   func add(a, b): return a + b
     *   func init(): x = 1 ; y = 2 ; z = 3
     * Multiple stmts separated by `;` on the same line are allowed.       */
    if (!check(p, TOK_NEWLINE) && !check(p, TOK_INDENT) &&
        !check(p, TOK_EOF) && !p->had_error) {
        ASTNode* s = parse_stmt(p);
        if (s) nodelist_push(&body, s);
        while (match(p, TOK_SEMICOLON)) {
            if (check(p, TOK_NEWLINE) || check(p, TOK_EOF) ||
                check(p, TOK_DEDENT)) break;
            s = parse_stmt(p);
            if (s) nodelist_push(&body, s);
        }
        /* Consume optional trailing newline so the surrounding parser is
         * left at a clean statement boundary.                              */
        skip_newlines(p);
        return body;
    }

    /* Indented block form */
    skip_newlines(p);

    if (!expect(p, TOK_INDENT)) return body;

    skip_newlines(p);

    while (!check(p, TOK_DEDENT) && !check(p, TOK_EOF) && !p->had_error) {
        skip_newlines(p);
        if (check(p, TOK_DEDENT) || check(p, TOK_EOF)) break;
        ASTNode* s = parse_stmt(p);
        if (s) nodelist_push(&body, s);
    }

    expect(p, TOK_DEDENT);
    return body;
}

/* =========================================================
 * Type parsing
 * ========================================================= */

static TypeNode parse_type(Parser* p) {
    TypeNode tn;
    memset(&tn, 0, sizeof(tn));

    /* pointer prefix */
    if (match(p, TOK_STAR)) {
        tn.is_ptr = 1;
    }

    Token* t = peek(p, 0);
    switch (t->kind) {
        case TOK_TY_SPECT:    strncpy(tn.name, "spect",    63); advance(p); break;
        case TOK_TY_INT:      strncpy(tn.name, "int",      63); advance(p); break;
        case TOK_TY_FLOAT:    strncpy(tn.name, "float",    63); advance(p); break;
        case TOK_TY_STR_T:    strncpy(tn.name, "str",      63); advance(p); break;
        case TOK_TY_BOOL:     strncpy(tn.name, "bool",     63); advance(p); break;
        case TOK_TY_BYTE:     strncpy(tn.name, "byte",     63); advance(p); break;
        case TOK_TY_DECINT:   strncpy(tn.name, "decint",   63); advance(p); break;
        case TOK_TY_WAVFLOAT: strncpy(tn.name, "wavfloat", 63); advance(p); break;
        case TOK_VOID:        strncpy(tn.name, "void",     63); advance(p); break;
        case TOK_IDENT:
            snprintf(tn.name, 64, "%.63s", t->text);
            advance(p);
            break;
        default:
            parse_error(p, "line %d:%d: expected type name, got '%s'",
                        t->line, t->col, t->text);
            return tn;
    }

    /* optional dimension brackets: SpectArray[N] / SpectMatrix[R,C] etc. */
    if (check(p, TOK_LBRACKET)) {
        advance(p); /* consume [ */
        while (!check(p, TOK_RBRACKET) && !check(p, TOK_EOF) && !p->had_error) {
            Token* dim_tok = peek(p, 0);
            if (dim_tok->kind == TOK_INT_LIT) {
                if (tn.ndims < 8)
                    tn.dims[tn.ndims++] = (int)dim_tok->data.int_val;
                advance(p);
            } else {
                parse_error(p, "line %d:%d: expected integer dimension in type, got '%s'",
                            dim_tok->line, dim_tok->col, dim_tok->text);
                break;
            }
            if (!match(p, TOK_COMMA)) break;
        }
        expect(p, TOK_RBRACKET);
    }

    return tn;
}

/* =========================================================
 * Param parsing
 * ========================================================= */

static ASTNode* parse_param(Parser* p) {
    Token* name_tok = peek(p, 0);
    ASTNode* nd = node_new(ND_PARAM, name_tok->line, name_tok->col);
    if (!nd) return NULL;
    nd->as.param.has_type    = 0;
    nd->as.param.default_val = NULL;

    if (name_tok->kind == TOK_SELF) {
        strncpy(nd->as.param.name, "self", 63);
        advance(p);
        return nd;
    }

    if (name_tok->kind != TOK_IDENT) {
        parse_error(p, "line %d:%d: expected parameter name, got '%s'",
                    name_tok->line, name_tok->col, name_tok->text);
        node_free(nd);
        return NULL;
    }
    snprintf(nd->as.param.name, 64, "%.63s", name_tok->text);
    advance(p);

    if (match(p, TOK_COLON)) {
        nd->as.param.type_annot = parse_type(p);
        nd->as.param.has_type   = 1;
    }

    if (match(p, TOK_ASSIGN)) {
        nd->as.param.default_val = parse_expr(p);
    }

    return nd;
}

/* parse_params — note: the func node must be filled in for vararg detection.
 * We parse params directly and set vararg info on the provided func node ptr.
 * When fnode is NULL (anonymous func), vararg is silently dropped. */
static NodeList parse_params_into(Parser* p, ASTNode* fnode) {
    NodeList params;
    nodelist_init(&params);

    expect(p, TOK_LPAREN);
    if (p->had_error) return params;

    skip_newlines(p);
    while (!check(p, TOK_RPAREN) && !check(p, TOK_EOF) && !p->had_error) {
        /* *args vararg parameter */
        if (check(p, TOK_STAR)) {
            advance(p); /* consume '*' */
            Token* vt = peek(p, 0);
            if (vt->kind == TOK_IDENT && fnode) {
                snprintf(fnode->as.func_def.vararg_name, 64, "%.63s", vt->text);
                fnode->as.func_def.has_vararg = 1;
                advance(p); /* consume ident */
            }
            /* *args must be the last param, so stop param loop */
            break;
        }
        ASTNode* param = parse_param(p);
        if (param) nodelist_push(&params, param);
        skip_newlines(p);
        if (!match(p, TOK_COMMA)) break;
        skip_newlines(p);
    }

    expect(p, TOK_RPAREN);
    return params;
}


/* =========================================================
 * Import
 * ========================================================= */

static ASTNode* parse_import(Parser* p) {
    Token* tok = expect(p, TOK_IMPORT);
    if (!tok) return NULL;

    ASTNode* nd = node_new(ND_IMPORT, tok->line, tok->col);
    if (!nd) return NULL;
    nd->as.import.is_from    = 0;
    nd->as.import.name_count = 0;
    nd->as.import.alias[0]   = '\0';
    nd->as.import.module[0]  = '\0';

    Token* mod = peek(p, 0);
    /* Accept IDENT, string literal, or any keyword that is also a module name.
     * Keywords like 'test', 'io', 'os', 'path', 'json', 'memory' etc. are valid
     * module names but may be tokenized as keyword tokens rather than TOK_IDENT. */
    int mod_is_name = (mod->kind == TOK_IDENT || mod->kind == TOK_STR_LIT
        || mod->kind == TOK_TEST_KW   /* test  */
        || mod->kind == TOK_EXPECT    /* expect */
        || mod->kind == TOK_LOOP      /* loop  */
        || mod->kind == TOK_REPEAT    /* repeat */
        || mod->kind == TOK_THINK     /* think */
        || mod->kind == TOK_YIELD     /* yield */
        || mod->kind == TOK_RAISE     /* raise */
        || mod->kind == TOK_REQUIRES  /* requires */
        || mod->kind == TOK_DRIFT     /* drift */
        || mod->kind == TOK_WHEN      /* when  */
        || mod->kind == TOK_EMIT      /* emit  */
        || mod->kind == TOK_PREDICT   /* predict */
    );
    if (mod_is_name) {
        snprintf(nd->as.import.module, 128, "%.127s", mod->text);
        advance(p);
        /* Handle dotted module names: spectra.tensor, spectra.memory, etc. */
        while (check(p, TOK_DOT)) {
            advance(p); /* consume '.' */
            Token* part = peek(p, 0);
            if (part->kind == TOK_IDENT) {
                size_t cur = strlen(nd->as.import.module);
                if (cur + 1 + strlen(part->text) < 127) {
                    nd->as.import.module[cur] = '.';
                    snprintf(nd->as.import.module + cur + 1, 127 - cur, "%s", part->text);
                    nd->as.import.module[127] = '\0';
                }
                advance(p);
            } else break;
        }
    } else {
        parse_error(p, "line %d:%d: expected module name after import", mod->line, mod->col);
        node_free(nd);
        return NULL;
    }

    if (match(p, TOK_AS)) {
        Token* alias = peek(p, 0);
        if (alias->kind == TOK_IDENT) {
            snprintf(nd->as.import.alias, 64, "%.63s", alias->text);
            advance(p);
        }
    }

    return nd;
}

static ASTNode* parse_from_import(Parser* p) {
    Token* tok = expect(p, TOK_FROM);
    if (!tok) return NULL;

    ASTNode* nd = node_new(ND_IMPORT, tok->line, tok->col);
    if (!nd) return NULL;
    nd->as.import.is_from    = 1;
    nd->as.import.name_count = 0;
    nd->as.import.alias[0]   = '\0';
    nd->as.import.module[0]  = '\0';

    Token* mod = peek(p, 0);
    if (mod->kind == TOK_IDENT || mod->kind == TOK_STR_LIT) {
        snprintf(nd->as.import.module, 128, "%.127s", mod->text);
        advance(p);
        /* Dotted module: from spectra.math import floor */
        while (check(p, TOK_DOT)) {
            advance(p);
            Token* part = peek(p, 0);
            if (part->kind == TOK_IDENT) {
                size_t cur = strlen(nd->as.import.module);
                if (cur + 1 + strlen(part->text) < 127) {
                    nd->as.import.module[cur] = '.';
                    snprintf(nd->as.import.module + cur + 1, 127 - cur, "%s", part->text);
                    nd->as.import.module[127] = '\0';
                }
                advance(p);
            } else break;
        }
    } else {
        parse_error(p, "line %d:%d: expected module name after from", mod->line, mod->col);
        node_free(nd);
        return NULL;
    }

    expect(p, TOK_IMPORT);
    if (p->had_error) { node_free(nd); return NULL; }

    /* parse name list */
    while (!check(p, TOK_NEWLINE) && !check(p, TOK_EOF) && !check(p, TOK_SEMICOLON)
           && !p->had_error) {
        Token* name_tok = peek(p, 0);
        if (name_tok->kind == TOK_IDENT && nd->as.import.name_count < 8) {
            snprintf(nd->as.import.names[nd->as.import.name_count], 64, "%.63s", name_tok->text);
            nd->as.import.name_count++;
            advance(p);
        } else break;
        if (!match(p, TOK_COMMA)) break;
    }

    return nd;
}

/* =========================================================
 * Function definition
 * ========================================================= */

static ASTNode* parse_func(Parser* p, int dec_count, char decorators[][32], int is_method, int is_probabilistic) {
    Token* tok = expect(p, TOK_FUNC);
    if (!tok) return NULL;

    Token* name_tok = peek(p, 0);
    if (name_tok->kind != TOK_IDENT) {
        parse_error(p, "line %d:%d: expected function name after 'func'",
                    name_tok->line, name_tok->col);
        return NULL;
    }

    ASTNode* nd = node_new(ND_FUNC_DEF, tok->line, tok->col);
    if (!nd) return NULL;
    snprintf(nd->as.func_def.name, 64, "%.63s", name_tok->text);
    advance(p);

    nd->as.func_def.is_method = is_method;
    nd->as.func_def.dec_count = (dec_count > 8) ? 8 : dec_count;
    nd->as.func_def.has_vararg = 0;
    nd->as.func_def.vararg_name[0] = '\0';
    nd->as.func_def.is_probabilistic = is_probabilistic;
    for (int i = 0; i < nd->as.func_def.dec_count; i++)
        strncpy(nd->as.func_def.decorators[i], decorators[i], 31);

    /* optional type params: <T, U, ...> */
    if (match(p, TOK_LT)) {
        /* just consume type param names until > — we don't build type-param nodes here */
        while (!check(p, TOK_GT) && !check(p, TOK_EOF) && !p->had_error) {
            advance(p);
            if (!match(p, TOK_COMMA)) break;
        }
        expect(p, TOK_GT);
    }

    /* parameters */
    nd->as.func_def.params = parse_params_into(p, nd);
    if (p->had_error) { node_free(nd); return NULL; }

    /* optional return type: -> type */
    memset(&nd->as.func_def.ret_type, 0, sizeof(TypeNode));
    if (match(p, TOK_ARROW)) {
        nd->as.func_def.ret_type = parse_type(p);
    }

    /* : */
    expect(p, TOK_COLON);
    if (p->had_error) { node_free(nd); return NULL; }

    /* body */
    nd->as.func_def.body = parse_block(p);
    return nd;
}

/* =========================================================
 * Struct definition
 * ========================================================= */

static ASTNode* parse_struct(Parser* p, int dec_count, char decorators[][32]) {
    Token* tok = expect(p, TOK_STRUCT);
    if (!tok) return NULL;

    Token* name_tok = peek(p, 0);
    if (name_tok->kind != TOK_IDENT) {
        parse_error(p, "line %d:%d: expected struct name after 'struct'",
                    name_tok->line, name_tok->col);
        return NULL;
    }

    ASTNode* nd = node_new(ND_STRUCT_DEF, tok->line, tok->col);
    if (!nd) return NULL;
    snprintf(nd->as.struct_def.name, 64, "%.63s", name_tok->text);
    nd->as.struct_def.parent_name[0] = '\0';
    advance(p);
    nodelist_init(&nd->as.struct_def.fields);
    nodelist_init(&nd->as.struct_def.methods);

    (void)dec_count; (void)decorators; /* stored if needed later */

    /* Optional inheritance:  struct Child(Parent): */
    if (check(p, TOK_LPAREN)) {
        advance(p);
        Token* ptok = peek(p, 0);
        if (ptok->kind != TOK_IDENT) {
            parse_error(p, "line %d:%d: expected parent struct name in 'struct %s(...)'",
                        ptok->line, ptok->col, nd->as.struct_def.name);
            node_free(nd); return NULL;
        }
        snprintf(nd->as.struct_def.parent_name, 64, "%.63s", ptok->text);
        advance(p);
        expect(p, TOK_RPAREN);
        if (p->had_error) { node_free(nd); return NULL; }
    }

    expect(p, TOK_COLON);
    if (p->had_error) { node_free(nd); return NULL; }

    skip_newlines(p);
    expect(p, TOK_INDENT);
    if (p->had_error) { node_free(nd); return NULL; }

    skip_newlines(p);
    while (!check(p, TOK_DEDENT) && !check(p, TOK_EOF) && !p->had_error) {
        skip_newlines(p);
        if (check(p, TOK_DEDENT) || check(p, TOK_EOF)) break;

        /* collect decorators for methods */
        int mdec_count = 0;
        char mdecs[8][32];
        memset(mdecs, 0, sizeof(mdecs));
        while (check(p, TOK_DECORATOR) && mdec_count < 8) {
            Token* dt = advance(p);
            snprintf(mdecs[mdec_count++], 32, "%.31s", dt->data.dec_name);
            skip_newlines(p);
        }

        if (check(p, TOK_FUNC)) {
            ASTNode* method = parse_func(p, mdec_count, mdecs, 1, 0);
            if (method) nodelist_push(&nd->as.struct_def.methods, method);
        } else if (check(p, TOK_IDENT)) {
            /* field definition: name: type [= default] */
            Token* fname = advance(p);
            ASTNode* field = node_new(ND_FIELD_DEF, fname->line, fname->col);
            if (!field) break;
            snprintf(field->as.field_def.name, 64, "%.63s", fname->text);
            field->as.field_def.default_val = NULL;

            expect(p, TOK_COLON);
            if (!p->had_error) {
                field->as.field_def.type_annot = parse_type(p);
            }
            if (!p->had_error && match(p, TOK_ASSIGN)) {
                field->as.field_def.default_val = parse_expr(p);
            }
            nodelist_push(&nd->as.struct_def.fields, field);
        } else {
            /* skip unknown token to avoid infinite loop */
            advance(p);
        }

        skip_newlines(p);
    }

    expect(p, TOK_DEDENT);
    return nd;
}

/* =========================================================
 * if / elif / else
 * ========================================================= */

static ASTNode* parse_if(Parser* p) {
    Token* tok = expect(p, TOK_IF);
    if (!tok) return NULL;

    ASTNode* nd = node_new(ND_IF, tok->line, tok->col);
    if (!nd) return NULL;
    nd->as.if_stmt.has_else  = 0;
    nd->as.if_stmt.elif_count = 0;
    for (int i = 0; i < 64; i++) {
        nd->as.if_stmt.elif_conds[i] = NULL;
        nodelist_init(&nd->as.if_stmt.elif_bodies[i]);
    }
    nodelist_init(&nd->as.if_stmt.else_body);

    nd->as.if_stmt.cond = parse_expr(p);
    expect(p, TOK_COLON);
    if (p->had_error) { node_free(nd); return NULL; }
    nd->as.if_stmt.then_body = parse_block(p);

    /* elif / else chains */
    while (!p->had_error) {
        skip_newlines(p);
        if (check(p, TOK_ELIF)) {
            advance(p);
            int ec = nd->as.if_stmt.elif_count;
            if (ec < 64) {
                nd->as.if_stmt.elif_conds[ec] = parse_expr(p);
                expect(p, TOK_COLON);
                if (p->had_error) break;
                nd->as.if_stmt.elif_bodies[ec] = parse_block(p);
                nd->as.if_stmt.elif_count++;
            }
        } else if (check(p, TOK_ELSE)) {
            advance(p);
            expect(p, TOK_COLON);
            if (p->had_error) break;
            nd->as.if_stmt.else_body = parse_block(p);
            nd->as.if_stmt.has_else  = 1;
            break;
        } else {
            break;
        }
    }

    return nd;
}

/* =========================================================
 * wave_if
 * ========================================================= */

static ASTNode* parse_wave_if(Parser* p) {
    Token* tok = expect(p, TOK_WAVE_IF);
    if (!tok) return NULL;

    ASTNode* nd = node_new(ND_WAVE_IF, tok->line, tok->col);
    if (!nd) return NULL;
    nd->as.wave_if.at_count = 0;
    nd->as.wave_if.has_else = 0;
    nodelist_init(&nd->as.wave_if.else_body);
    for (int i = 0; i < 16; i++)
        nodelist_init(&nd->as.wave_if.at_bodies[i]);

    nd->as.wave_if.subject = parse_expr(p);
    expect(p, TOK_COLON);
    if (p->had_error) { node_free(nd); return NULL; }

    skip_newlines(p);
    expect(p, TOK_INDENT);
    if (p->had_error) { node_free(nd); return NULL; }
    skip_newlines(p);

    while (!check(p, TOK_DEDENT) && !check(p, TOK_EOF) && !p->had_error) {
        skip_newlines(p);
        if (check(p, TOK_DEDENT) || check(p, TOK_EOF)) break;

        if (check(p, TOK_AT_KW)) {
            advance(p); /* consume 'at' */
            Token* val_tok = peek(p, 0);
            int at_val = 0;
            if (val_tok->kind == TOK_INT_LIT) {
                at_val = (int)val_tok->data.int_val;
                advance(p);
            } else {
                parse_error(p, "line %d:%d: expected integer after 'at'",
                            val_tok->line, val_tok->col);
                break;
            }
            expect(p, TOK_COLON);
            if (p->had_error) break;

            int idx = nd->as.wave_if.at_count;
            if (idx < 16) {
                nd->as.wave_if.at_vals[idx] = at_val;
                nd->as.wave_if.at_bodies[idx] = parse_block(p);
                nd->as.wave_if.at_count++;
            }
        } else if (check(p, TOK_ELSE)) {
            advance(p);
            expect(p, TOK_COLON);
            if (p->had_error) break;
            nd->as.wave_if.else_body = parse_block(p);
            nd->as.wave_if.has_else  = 1;
        } else {
            advance(p); /* skip unexpected */
        }

        skip_newlines(p);
    }

    expect(p, TOK_DEDENT);
    return nd;
}

/* =========================================================
 * for loop (range-based or wave-for)
 * ========================================================= */

static ASTNode* parse_for(Parser* p) {
    Token* tok = expect(p, TOK_FOR);
    if (!tok) return NULL;

    /* peek: if we see "ident, ident in" -> wave_for */
    Token* t0 = peek(p, 0);
    Token* t1 = peek(p, 1);
    Token* t2 = peek(p, 2);

    if (t0->kind == TOK_IDENT && t1->kind == TOK_COMMA && t2->kind == TOK_IDENT) {
        /* wave_for: state, weight in subject: */
        ASTNode* nd = node_new(ND_WAVE_FOR, tok->line, tok->col);
        if (!nd) return NULL;
        snprintf(nd->as.wave_for.state_var, 64, "%.63s", t0->text);
        advance(p); /* state */
        advance(p); /* , */
        snprintf(nd->as.wave_for.weight_var, 64, "%.63s", t2->text);
        advance(p); /* weight */

        expect(p, TOK_IN);
        if (p->had_error) { node_free(nd); return NULL; }

        nd->as.wave_for.subject = parse_expr(p);
        expect(p, TOK_COLON);
        if (p->had_error) { node_free(nd); return NULL; }
        nd->as.wave_for.body = parse_block(p);
        return nd;
    }

    /* regular for */
    ASTNode* nd = node_new(ND_FOR, tok->line, tok->col);
    if (!nd) return NULL;
    nd->as.for_stmt.target[0] = '\0';
    nd->as.for_stmt.is_async = 0;

    Token* tgt = peek(p, 0);
    if (tgt->kind == TOK_IDENT) {
        snprintf(nd->as.for_stmt.target, 64, "%.63s", tgt->text);
        advance(p);
    } else {
        parse_error(p, "line %d:%d: expected loop variable after 'for'",
                    tgt->line, tgt->col);
        node_free(nd);
        return NULL;
    }

    expect(p, TOK_IN);
    if (p->had_error) { node_free(nd); return NULL; }

    nd->as.for_stmt.iterable = parse_expr(p);
    expect(p, TOK_COLON);
    if (p->had_error) { node_free(nd); return NULL; }
    nd->as.for_stmt.body = parse_block(p);
    return nd;
}

/* =========================================================
 * while loop
 * ========================================================= */

static ASTNode* parse_while(Parser* p) {
    Token* tok = expect(p, TOK_WHILE);
    if (!tok) return NULL;

    ASTNode* nd = node_new(ND_WHILE, tok->line, tok->col);
    if (!nd) return NULL;

    nd->as.while_stmt.cond = parse_expr(p);
    expect(p, TOK_COLON);
    if (p->had_error) { node_free(nd); return NULL; }
    nd->as.while_stmt.body = parse_block(p);
    return nd;
}

/* =========================================================
 * try / except
 * ========================================================= */

static ASTNode* parse_try(Parser* p) {
    Token* tok = expect(p, TOK_TRY);
    if (!tok) return NULL;

    ASTNode* nd = node_new(ND_TRY, tok->line, tok->col);
    if (!nd) return NULL;
    nd->as.try_stmt.has_except = 0;
    nd->as.try_stmt.exc_var[0] = '\0';

    expect(p, TOK_COLON);
    if (p->had_error) { node_free(nd); return NULL; }
    nd->as.try_stmt.try_body = parse_block(p);

    /* optional except clause */
    skip_newlines(p);
    if (check(p, TOK_EXCEPT)) {
        advance(p); /* consume 'except' */
        nd->as.try_stmt.has_except = 1;

        /* optional binding: except e: or except SomeError as e: */
        if (check(p, TOK_IDENT)) {
            Token* exc_tok = peek(p, 0);
            /* check if next is 'as' or ':' */
            if (peek(p, 1)->kind == TOK_AS) {
                advance(p); /* skip error type */
                advance(p); /* skip 'as' */
                Token* var_tok = peek(p, 0);
                if (var_tok->kind == TOK_IDENT) {
                    snprintf(nd->as.try_stmt.exc_var, 64, "%.63s", var_tok->text);
                    advance(p);
                }
            } else if (peek(p, 1)->kind == TOK_COLON) {
                /* bare name binding: except e: */
                snprintf(nd->as.try_stmt.exc_var, 64, "%.63s", exc_tok->text);
                advance(p);
            }
        }

        expect(p, TOK_COLON);
        if (p->had_error) { node_free(nd); return NULL; }
        nd->as.try_stmt.handler = parse_block(p);
    }

    return nd;
}

/* =========================================================
 * with statement
 * ========================================================= */

static ASTNode* parse_with(Parser* p) {
    Token* tok = expect(p, TOK_WITH);
    if (!tok) return NULL;

    ASTNode* nd = node_new(ND_WITH, tok->line, tok->col);
    if (!nd) return NULL;
    nd->as.with_stmt.alias[0] = '\0';
    nodelist_init(&nd->as.with_stmt.body);

    nd->as.with_stmt.expr = parse_expr(p);
    if (p->had_error) { node_free(nd); return NULL; }

    /* optional: as name */
    if (check(p, TOK_AS)) {
        advance(p); /* consume 'as' */
        Token* name_tok = peek(p, 0);
        if (name_tok->kind == TOK_IDENT) {
            advance(p);
            snprintf(nd->as.with_stmt.alias, 64, "%.63s", name_tok->text);
        } else {
            parse_error(p, "expected identifier after 'as' in with statement");
            node_free(nd);
            return NULL;
        }
    }

    expect(p, TOK_COLON);
    if (p->had_error) { node_free(nd); return NULL; }
    nd->as.with_stmt.body = parse_block(p);

    return nd;
}

/* =========================================================
 * match statement
 * ========================================================= */

static ASTNode* parse_match(Parser* p) {
    Token* tok = expect(p, TOK_MATCH);
    if (!tok) return NULL;

    ASTNode* nd = node_new(ND_MATCH, tok->line, tok->col);
    if (!nd) return NULL;
    nodelist_init(&nd->as.match.cases);

    nd->as.match.subject = parse_expr(p);
    expect(p, TOK_COLON);
    if (p->had_error) { node_free(nd); return NULL; }

    skip_newlines(p);
    expect(p, TOK_INDENT);
    if (p->had_error) { node_free(nd); return NULL; }
    skip_newlines(p);

    while (!check(p, TOK_DEDENT) && !check(p, TOK_EOF) && !p->had_error) {
        skip_newlines(p);
        if (check(p, TOK_DEDENT) || check(p, TOK_EOF)) break;

        /* Soft-keyword: consume optional leading 'case' identifier so that
         * both  ">= 90:"  and  "case >= 90:"  (Python-style) are accepted.
         * Only consume when the NEXT token (peek 1) is not ':', so that a
         * bare  "case:"  arm (matching the identifier literally named "case")
         * still stores "case" as the pattern rather than producing a parse error. */
        if (peek(p, 0)->kind == TOK_IDENT &&
            strcmp(peek(p, 0)->text, "case") == 0 &&
            peek(p, 1)->kind != TOK_COLON) {
            advance(p);
        }

        Token* pat_tok = peek(p, 0);
        /* Accept: IDENT, INT_LIT, FLOAT_LIT, STR_LIT, MINUS,
         *         comparison operators (>=, >, <=, <),
         *         range  N..M  (detected after parsing first number),
         *         LPAREN for tuple patterns (a, b),
         *         LBRACKET for list patterns [head, ...tail]  */
        if (pat_tok->kind != TOK_IDENT &&
            pat_tok->kind != TOK_INT_LIT &&
            pat_tok->kind != TOK_FLOAT_LIT &&
            pat_tok->kind != TOK_STR_LIT &&
            pat_tok->kind != TOK_MINUS &&
            pat_tok->kind != TOK_GTE &&
            pat_tok->kind != TOK_GT  &&
            pat_tok->kind != TOK_LTE &&
            pat_tok->kind != TOK_LT  &&
            pat_tok->kind != TOK_LPAREN &&
            pat_tok->kind != TOK_LBRACKET) {
            parse_error(p, "line %d:%d: expected pattern in match case, got '%s'",
                        pat_tok->line, pat_tok->col, pat_tok->text);
            break;
        }

        ASTNode* cas = node_new(ND_MATCH_CASE, pat_tok->line, pat_tok->col);
        if (!cas) break;
        cas->as.match_case.binding_count = 0;
        nodelist_init(&cas->as.match_case.body);

        /* Build pattern string — buffer is 48 bytes (pattern[48] in ast.h) */
#define PAT_SZ ((int)sizeof(cas->as.match_case.pattern))
        if (pat_tok->kind == TOK_GTE || pat_tok->kind == TOK_GT ||
            pat_tok->kind == TOK_LTE || pat_tok->kind == TOK_LT) {
            /* Comparison pattern: >=N  >N  <=N  <N */
            const char* op = (pat_tok->kind == TOK_GTE) ? ">=" :
                             (pat_tok->kind == TOK_GT)  ? ">"  :
                             (pat_tok->kind == TOK_LTE) ? "<=" : "<";
            advance(p); /* consume operator */
            Token* num_tok = peek(p, 0);
            if (num_tok->kind == TOK_INT_LIT) {
                snprintf(cas->as.match_case.pattern, PAT_SZ, "%s%" PRId64, op, num_tok->data.int_val);
                advance(p);
            } else if (num_tok->kind == TOK_FLOAT_LIT) {
                snprintf(cas->as.match_case.pattern, PAT_SZ, "%s%g", op, num_tok->data.float_val);
                advance(p);
            } else {
                strncpy(cas->as.match_case.pattern, op, PAT_SZ - 1);
                cas->as.match_case.pattern[PAT_SZ - 1] = '\0';
            }
        } else if (pat_tok->kind == TOK_INT_LIT) {
            /* could be  N  or  N..M  (range) */
            advance(p);
            if (check(p, TOK_DOTDOT)) {
                advance(p); /* consume '..' */
                Token* hi_tok = peek(p, 0);
                if (hi_tok->kind == TOK_INT_LIT) {
                    snprintf(cas->as.match_case.pattern, PAT_SZ, "%" PRId64 "..%" PRId64,
                             pat_tok->data.int_val, hi_tok->data.int_val);
                    advance(p);
                } else if (hi_tok->kind == TOK_FLOAT_LIT) {
                    snprintf(cas->as.match_case.pattern, PAT_SZ, "%" PRId64 "..%g",
                             pat_tok->data.int_val, hi_tok->data.float_val);
                    advance(p);
                } else {
                    snprintf(cas->as.match_case.pattern, PAT_SZ, "%" PRId64, pat_tok->data.int_val);
                }
            } else {
                snprintf(cas->as.match_case.pattern, PAT_SZ, "%" PRId64, pat_tok->data.int_val);
            }
        } else if (pat_tok->kind == TOK_FLOAT_LIT) {
            advance(p);
            if (check(p, TOK_DOTDOT)) {
                advance(p);
                Token* hi_tok = peek(p, 0);
                if (hi_tok->kind == TOK_INT_LIT || hi_tok->kind == TOK_FLOAT_LIT) {
                    double hi = hi_tok->kind == TOK_INT_LIT ? (double)hi_tok->data.int_val
                                                            : hi_tok->data.float_val;
                    snprintf(cas->as.match_case.pattern, PAT_SZ, "%g..%g", pat_tok->data.float_val, hi);
                    advance(p);
                } else {
                    snprintf(cas->as.match_case.pattern, PAT_SZ, "%g", pat_tok->data.float_val);
                }
            } else {
                snprintf(cas->as.match_case.pattern, PAT_SZ, "%g", pat_tok->data.float_val);
            }
        } else if (pat_tok->kind == TOK_STR_LIT) {
            const char* sv = pat_tok->data.c_code ? pat_tok->data.c_code : pat_tok->text;
            strncpy(cas->as.match_case.pattern, sv, PAT_SZ - 1);
            cas->as.match_case.pattern[PAT_SZ - 1] = '\0';
            advance(p);
        } else if (pat_tok->kind == TOK_MINUS) {
            /* negative number literal */
            advance(p); /* consume '-' */
            Token* num_tok = peek(p, 0);
            if (num_tok->kind == TOK_INT_LIT) {
                snprintf(cas->as.match_case.pattern, PAT_SZ, "-%" PRId64, num_tok->data.int_val);
                advance(p);
            } else if (num_tok->kind == TOK_FLOAT_LIT) {
                snprintf(cas->as.match_case.pattern, PAT_SZ, "-%g", num_tok->data.float_val);
                advance(p);
            } else {
                strncpy(cas->as.match_case.pattern, "-", PAT_SZ - 1);
                cas->as.match_case.pattern[PAT_SZ - 1] = '\0';
            }
        } else if (pat_tok->kind == TOK_LPAREN) {
            /* Tuple destructuring pattern: (a, b, c)
             * Consume '(', parse comma-separated IDENT bindings, consume ')'.
             * Store pattern as "(N)" where N = element count. */
            advance(p); /* consume '(' */
            int n = 0;
            while (!check(p, TOK_RPAREN) && !check(p, TOK_EOF) && !p->had_error) {
                Token* bind = peek(p, 0);
                if (bind->kind == TOK_IDENT && n < 4) {
                    snprintf(cas->as.match_case.bindings[n], 64, "%.63s", bind->text);
                    cas->as.match_case.bindings[n][63] = '\0';
                    n++;
                    advance(p);
                } else break;
                if (!match(p, TOK_COMMA)) break;
            }
            expect(p, TOK_RPAREN);
            cas->as.match_case.binding_count = n;
            snprintf(cas->as.match_case.pattern, PAT_SZ, "(%d)", n);
        } else if (pat_tok->kind == TOK_LBRACKET) {
            /* List destructuring pattern: [a, b, ...tail] or [a, b, c]
             * Consume '[', parse comma-separated names; if a name starts with
             * '...' (DOT_DOT_DOT / ELLIPSIS), treat as rest binding.
             * Store pattern as "[N]" (exact) or "[N+]" (head + rest). */
            advance(p); /* consume '[' */
            int n = 0;
            int has_rest = 0;
            while (!check(p, TOK_RBRACKET) && !check(p, TOK_EOF) && !p->had_error) {
                /* Check for ...name (rest binding): represented as DOT DOT DOT IDENT
                 * or as a single TOK_DOTDOT followed by DOT and IDENT — but the
                 * simplest approach: if current token is TOK_DOTDOT, consume it and
                 * the next DOT is part of the ellipsis; then consume IDENT.
                 * Actually the lexer produces two tokens for "...": TOK_DOTDOT + TOK_DOT
                 * or just part of IDENT. Let's handle both "..." as three dots by
                 * checking for TOK_DOTDOT first then looking for another DOT, as well
                 * as recognising a text starting with "..." in an IDENT token. */
                Token* cur = peek(p, 0);
                if (cur->kind == TOK_DOTDOT) {
                    /* Consume ".." and check for extra "." */
                    advance(p);
                    if (peek(p, 0)->kind == TOK_DOT) advance(p); /* consume third dot */
                    Token* rest_name = peek(p, 0);
                    if (rest_name->kind == TOK_IDENT && n < 4) {
                        char buf[260];
                        snprintf(buf, sizeof(buf), "...%s", rest_name->text);
                        snprintf(cas->as.match_case.bindings[n], 64, "%.63s", buf);
                        cas->as.match_case.bindings[n][63] = '\0';
                        n++;
                        has_rest = 1;
                        advance(p);
                    }
                    break; /* rest must be last */
                } else if (cur->kind == TOK_IDENT) {
                    /* Check if text itself starts with "..." (tokenizer may produce it) */
                    if (cur->text[0] == '.' && cur->text[1] == '.' && cur->text[2] == '.') {
                        if (n < 4) {
                            snprintf(cas->as.match_case.bindings[n], 64, "%.63s", cur->text);
                            cas->as.match_case.bindings[n][63] = '\0';
                            n++;
                            has_rest = 1;
                            advance(p);
                        }
                        break;
                    }
                    if (n < 4) {
                        snprintf(cas->as.match_case.bindings[n], 64, "%.63s", cur->text);
                        cas->as.match_case.bindings[n][63] = '\0';
                        n++;
                        advance(p);
                    } else break;
                } else break;
                if (!match(p, TOK_COMMA)) break;
            }
            expect(p, TOK_RBRACKET);
            cas->as.match_case.binding_count = n;
            /* Non-rest count = n - has_rest */
            int exact_n = n - has_rest;
            if (has_rest)
                snprintf(cas->as.match_case.pattern, PAT_SZ, "[%d+]", exact_n);
            else
                snprintf(cas->as.match_case.pattern, PAT_SZ, "[%d]", exact_n);
        } else {
            snprintf(cas->as.match_case.pattern, 16, "%.15s", pat_tok->text);
            advance(p); /* consume pattern name */
        }

        /* optional bindings: (a, b, ...) — only when pattern is a plain name */
        if (cas->as.match_case.pattern[0] != '(' &&
            cas->as.match_case.pattern[0] != '[' &&
            match(p, TOK_LPAREN)) {
            while (!check(p, TOK_RPAREN) && !check(p, TOK_EOF) && !p->had_error) {
                Token* bind = peek(p, 0);
                if (bind->kind == TOK_IDENT && cas->as.match_case.binding_count < 4) {
                    snprintf(cas->as.match_case.bindings[cas->as.match_case.binding_count], 64, "%.63s", bind->text);
                    cas->as.match_case.binding_count++;
                    advance(p);
                } else break;
                if (!match(p, TOK_COMMA)) break;
            }
            expect(p, TOK_RPAREN);
        }

        expect(p, TOK_COLON);
        if (p->had_error) { node_free(cas); break; }
        cas->as.match_case.body = parse_block(p);
        nodelist_push(&nd->as.match.cases, cas);

        skip_newlines(p);
    }

    expect(p, TOK_DEDENT);
    return nd;
}

/* =========================================================
 * return statement
 * ========================================================= */

static ASTNode* parse_return(Parser* p) {
    Token* tok = expect(p, TOK_RETURN);
    if (!tok) return NULL;

    ASTNode* nd = node_new(ND_RETURN, tok->line, tok->col);
    if (!nd) return NULL;
    nd->as.ret.value = NULL;

    /* return with no value: followed by newline, DEDENT, or EOF */
    if (!check(p, TOK_NEWLINE) && !check(p, TOK_DEDENT) && !check(p, TOK_EOF)
        && !check(p, TOK_SEMICOLON)) {
        nd->as.ret.value = parse_expr(p);
    }

    return nd;
}

/* =========================================================
 * Assignment or expression statement
 * ========================================================= */

static ASTNode* parse_assignment_or_expr(Parser* p) {
    Token* cur = peek(p, 0);
    Token* nxt = peek(p, 1);

    /* Destructuring assignment: ident, ident [, ident]* = expr */
    if (cur->kind == TOK_IDENT && nxt->kind == TOK_COMMA) {
        /* Lookahead to verify it's really ident, ident [, ident]* = */
        int scan = 1;
        while (peek(p, scan)->kind == TOK_COMMA && peek(p, scan+1)->kind == TOK_IDENT)
            scan += 2;
        if (peek(p, scan)->kind == TOK_ASSIGN) {
            /* Parse targets */
            ASTNode* nd = node_new(ND_DESTRUCT_ASSIGN, cur->line, cur->col);
            if (!nd) return NULL;
            nd->as.destruct_assign.target_count = 0;
            nd->as.destruct_assign.value = NULL;

            while (peek(p, 0)->kind == TOK_IDENT &&
                   nd->as.destruct_assign.target_count < 8) {
                Token* t = advance(p);
                int idx = nd->as.destruct_assign.target_count++;
                snprintf(nd->as.destruct_assign.targets[idx], 64, "%.63s", t->text);
                if (!match(p, TOK_COMMA)) break;
            }
            if (!expect(p, TOK_ASSIGN)) { node_free(nd); return NULL; }

            /* Parse RHS as a comma-separated list or single expr.
               Build an array_lit if multiple comma-separated exprs. */
            ASTNode* first = parse_expr(p);
            if (p->had_error) { node_free(nd); return NULL; }
            if (check(p, TOK_COMMA)) {
                /* Multiple RHS values -> wrap in ND_ARRAY_LIT */
                ASTNode* arr = node_new(ND_ARRAY_LIT, first->line, first->col);
                if (!arr) { node_free(first); node_free(nd); return NULL; }
                nodelist_init(&arr->as.array_lit.elements);
                nodelist_push(&arr->as.array_lit.elements, first);
                while (match(p, TOK_COMMA) && !p->had_error) {
                    ASTNode* e = parse_expr(p);
                    if (e) nodelist_push(&arr->as.array_lit.elements, e);
                }
                nd->as.destruct_assign.value = arr;
            } else {
                nd->as.destruct_assign.value = first;
            }
            return nd;
        }
    }

    /* typed assignment: ident : type = expr */
    if (cur->kind == TOK_IDENT && nxt->kind == TOK_COLON) {
        /* check if this is actually a typed assignment (not just a block label) */
        /* we treat "ident : type = expr" as typed assignment */
        Token* saved = cur;
        ASTNode* target = node_new(ND_IDENT, cur->line, cur->col);
        if (!target) return NULL;
        snprintf(target->as.ident.name, 64, "%.63s", cur->text);
        advance(p); /* ident */
        advance(p); /* : */

        TypeNode tn = parse_type(p);
        if (p->had_error) { node_free(target); return NULL; }

        if (!match(p, TOK_ASSIGN)) {
            parse_error(p, "line %d:%d: expected '=' after typed variable declaration",
                        saved->line, saved->col);
            node_free(target);
            return NULL;
        }

        ASTNode* val = parse_expr(p);
        ASTNode* nd  = node_new(ND_ASSIGN, saved->line, saved->col);
        if (!nd) { node_free(target); node_free(val); return NULL; }
        nd->as.assign.target   = target;
        nd->as.assign.value    = val;
        nd->as.assign.type_annot = tn;
        nd->as.assign.has_type   = 1;
        return nd;
    }

    /* plain assignment: ident = expr  (target may be more complex via parse_expr) */
    if (cur->kind == TOK_IDENT && nxt->kind == TOK_ASSIGN) {
        ASTNode* target = node_new(ND_IDENT, cur->line, cur->col);
        if (!target) return NULL;
        snprintf(target->as.ident.name, 64, "%.63s", cur->text);
        advance(p); /* ident */
        advance(p); /* = */

        ASTNode* val = parse_expr(p);
        ASTNode* nd  = node_new(ND_ASSIGN, cur->line, cur->col);
        if (!nd) { node_free(target); node_free(val); return NULL; }
        nd->as.assign.target   = target;
        nd->as.assign.value    = val;
        nd->as.assign.has_type = 0;
        memset(&nd->as.assign.type_annot, 0, sizeof(TypeNode));
        return nd;
    }

    /* augmented assignment: ident op= expr */
    if (cur->kind == TOK_IDENT && (nxt->kind == TOK_PLUS_ASSIGN ||
                                    nxt->kind == TOK_MINUS_ASSIGN ||
                                    nxt->kind == TOK_STAR_ASSIGN)) {
        ASTNode* target = node_new(ND_IDENT, cur->line, cur->col);
        if (!target) return NULL;
        snprintf(target->as.ident.name, 64, "%.63s", cur->text);
        advance(p); /* ident */
        Token* op_tok = advance(p); /* op= */

        const char* op_str = "+=";
        if (op_tok->kind == TOK_MINUS_ASSIGN) op_str = "-=";
        else if (op_tok->kind == TOK_STAR_ASSIGN) op_str = "*=";

        ASTNode* val = parse_expr(p);
        ASTNode* nd  = node_new(ND_AUG_ASSIGN, cur->line, cur->col);
        if (!nd) { node_free(target); node_free(val); return NULL; }
        nd->as.aug_assign.target = target;
        nd->as.aug_assign.value  = val;
        strncpy(nd->as.aug_assign.op, op_str, 3);
        return nd;
    }

    /* expression statement — but we need to check for complex assignment targets
     * like a.b = expr or a[i] = expr after we parse the LHS */
    ASTNode* lhs = parse_expr(p);
    if (p->had_error || !lhs) return lhs;

    if (check(p, TOK_ASSIGN)) {
        advance(p);
        ASTNode* val = parse_expr(p);
        ASTNode* nd  = node_new(ND_ASSIGN, lhs->line, lhs->col);
        if (!nd) { node_free(lhs); node_free(val); return NULL; }
        nd->as.assign.target   = lhs;
        nd->as.assign.value    = val;
        nd->as.assign.has_type = 0;
        memset(&nd->as.assign.type_annot, 0, sizeof(TypeNode));
        return nd;
    }

    if (check(p, TOK_PLUS_ASSIGN) || check(p, TOK_MINUS_ASSIGN) || check(p, TOK_STAR_ASSIGN)) {
        Token* op_tok = advance(p);
        const char* op_str = "+=";
        if (op_tok->kind == TOK_MINUS_ASSIGN) op_str = "-=";
        else if (op_tok->kind == TOK_STAR_ASSIGN) op_str = "*=";

        ASTNode* val = parse_expr(p);
        ASTNode* nd  = node_new(ND_AUG_ASSIGN, lhs->line, lhs->col);
        if (!nd) { node_free(lhs); node_free(val); return NULL; }
        nd->as.aug_assign.target = lhs;
        nd->as.aug_assign.value  = val;
        strncpy(nd->as.aug_assign.op, op_str, 3);
        return nd;
    }

    /* plain expression statement */
    ASTNode* nd = node_new(ND_EXPR_STMT, lhs->line, lhs->col);
    if (!nd) { node_free(lhs); return NULL; }
    nd->as.expr_stmt.expr = lhs;
    return nd;
}

/* =========================================================
 * parse_agent — agent "Name": on event: body
 * ========================================================= */

static ASTNode* parse_agent(Parser* p) {
    Token* tok = expect(p, TOK_AGENT);
    if (!tok) return NULL;

    ASTNode* nd = node_new(ND_AGENT_DEF, tok->line, tok->col);
    if (!nd) return NULL;
    nodelist_init(&nd->as.agent_def.handlers);
    nd->as.agent_def.name[0] = '\0';

    /* optional name string or ident */
    if (check(p, TOK_STR_LIT)) {
        Token* name_tok = advance(p);
        snprintf(nd->as.agent_def.name, 128, "%.127s", name_tok->data.c_code ? name_tok->data.c_code : name_tok->text);
    } else if (check(p, TOK_IDENT)) {
        Token* name_tok = advance(p);
        snprintf(nd->as.agent_def.name, 128, "%.127s", name_tok->text);
    }

    expect(p, TOK_COLON);
    if (p->had_error) { node_free(nd); return NULL; }

    skip_newlines(p);
    expect(p, TOK_INDENT);
    if (p->had_error) { node_free(nd); return NULL; }
    skip_newlines(p);

    while (!check(p, TOK_DEDENT) && !check(p, TOK_EOF) && !p->had_error) {
        skip_newlines(p);
        if (check(p, TOK_DEDENT) || check(p, TOK_EOF)) break;
        if (!check(p, TOK_ON)) {
            Token* bad = peek(p, 0);
            parse_error(p, "line %d:%d: expected 'on' inside agent body",
                        bad->line, bad->col);
            break;
        }
        Token* on_tok = advance(p);
        ASTNode* handler = node_new(ND_ON_HANDLER, on_tok->line, on_tok->col);
        if (!handler) break;
        nodelist_init(&handler->as.on_handler.body);
        handler->as.on_handler.has_param = 0;
        handler->as.on_handler.param[0]  = '\0';

        Token* event_tok = peek(p, 0);
        if (event_tok->kind == TOK_IDENT) {
            snprintf(handler->as.on_handler.event, 32, "%.31s", event_tok->text);
            advance(p);
        } else {
            parse_error(p, "line %d:%d: expected event name after 'on'",
                        event_tok->line, event_tok->col);
            node_free(handler); break;
        }

        if (check(p, TOK_LPAREN)) {
            advance(p);
            if (check(p, TOK_IDENT)) {
                Token* param_tok = advance(p);
                snprintf(handler->as.on_handler.param, 64, "%.63s", param_tok->text);
                handler->as.on_handler.has_param = 1;
            }
            expect(p, TOK_RPAREN);
            if (p->had_error) { node_free(handler); break; }
        }

        expect(p, TOK_COLON);
        if (p->had_error) { node_free(handler); break; }
        handler->as.on_handler.body = parse_block(p);
        nodelist_push(&nd->as.agent_def.handlers, handler);
        skip_newlines(p);
    }

    expect(p, TOK_DEDENT);
    return nd;
}

/* =========================================================
 * parse_reflect — reflect <expr>
 * ========================================================= */

static ASTNode* parse_reflect(Parser* p) {
    Token* tok = expect(p, TOK_REFLECT);
    if (!tok) return NULL;
    ASTNode* nd = node_new(ND_REFLECT_STMT, tok->line, tok->col);
    if (!nd) return NULL;
    nd->as.reflect_stmt.expr = parse_expr(p);
    return nd;
}

/* =========================================================
 * parse_spawn — spawn [name]: body
 * ========================================================= */

static ASTNode* parse_spawn(Parser* p) {
    Token* tok = advance(p); /* consume TOK_SPAWN */
    ASTNode* nd = node_new(ND_SPAWN_STMT, tok->line, tok->col);
    if (!nd) return NULL;
    nodelist_init(&nd->as.spawn_stmt.body);
    nd->as.spawn_stmt.name[0] = '\0';

    /* optional name: string literal or "ident :" */
    if (check(p, TOK_STR_LIT)) {
        Token* nt = advance(p);
        const char* src = nt->data.c_code ? nt->data.c_code : nt->text;
        snprintf(nd->as.spawn_stmt.name, 128, "%.127s", src);
    } else if (check(p, TOK_IDENT) && peek(p, 1)->kind == TOK_COLON) {
        snprintf(nd->as.spawn_stmt.name, 128, "%.127s", peek(p, 0)->text);
        advance(p); /* consume ident */
    }

    expect(p, TOK_COLON);
    if (p->had_error) { node_free(nd); return NULL; }
    nd->as.spawn_stmt.body = parse_block(p);
    return nd;
}

/* =========================================================
 * parse_loop — loop: body
 * ========================================================= */
static ASTNode* parse_loop(Parser* p) {
    Token* tok = advance(p); /* consume TOK_LOOP */
    ASTNode* nd = node_new(ND_LOOP_STMT, tok->line, tok->col);
    if (!nd) return NULL;
    nodelist_init(&nd->as.loop_stmt.body);
    expect(p, TOK_COLON);
    if (p->had_error) { node_free(nd); return NULL; }
    nd->as.loop_stmt.body = parse_block(p);
    return nd;
}

/* =========================================================
 * parse_repeat — repeat <expr>: body
 * ========================================================= */
static ASTNode* parse_repeat(Parser* p) {
    Token* tok = advance(p); /* consume TOK_REPEAT */
    ASTNode* nd = node_new(ND_REPEAT_STMT, tok->line, tok->col);
    if (!nd) return NULL;
    nd->as.repeat_stmt.count_expr = parse_expr(p);
    if (p->had_error) { node_free(nd); return NULL; }
    expect(p, TOK_COLON);
    if (p->had_error) { node_free(nd); return NULL; }
    nd->as.repeat_stmt.body = parse_block(p);
    return nd;
}

/* =========================================================
 * parse_think — think ["name"]: body
 * ========================================================= */
static ASTNode* parse_think(Parser* p) {
    Token* tok = advance(p); /* consume TOK_THINK */
    ASTNode* nd = node_new(ND_THINK_STMT, tok->line, tok->col);
    if (!nd) return NULL;
    nodelist_init(&nd->as.think_stmt.body);
    nd->as.think_stmt.name[0] = '\0';

    if (check(p, TOK_STR_LIT)) {
        Token* nt = advance(p);
        const char* src = nt->data.c_code ? nt->data.c_code : nt->text;
        snprintf(nd->as.think_stmt.name, 128, "%.127s", src);
    } else if (check(p, TOK_IDENT) && peek(p, 1)->kind == TOK_COLON) {
        snprintf(nd->as.think_stmt.name, 128, "%.127s", peek(p, 0)->text);
        advance(p);
    }

    expect(p, TOK_COLON);
    if (p->had_error) { node_free(nd); return NULL; }
    nd->as.think_stmt.body = parse_block(p);
    return nd;
}

/* =========================================================
 * parse_when — when <expr>: body
 * ========================================================= */
static ASTNode* parse_when(Parser* p) {
    Token* tok = advance(p); /* consume TOK_WHEN */
    ASTNode* nd = node_new(ND_WHEN_STMT, tok->line, tok->col);
    if (!nd) return NULL;
    nd->as.when_stmt.cond = parse_expr(p);
    expect(p, TOK_COLON);
    if (p->had_error) { node_free(nd); return NULL; }
    nd->as.when_stmt.body = parse_block(p);
    return nd;
}

/* =========================================================
 * parse_pipeline — pipeline name: INDENT step name: expr DEDENT
 * ========================================================= */
static ASTNode* parse_pipeline(Parser* p) {
    Token* tok = advance(p); /* consume TOK_PIPELINE */
    ASTNode* nd = node_new(ND_PIPELINE_DEF, tok->line, tok->col);
    if (!nd) return NULL;
    nd->as.pipeline_def.step_count = 0;
    nd->as.pipeline_def.name[0] = '\0';

    Token* name_tok = peek(p, 0);
    if (name_tok->kind == TOK_IDENT) {
        snprintf(nd->as.pipeline_def.name, 64, "%.63s", name_tok->text);
        advance(p);
    }

    expect(p, TOK_COLON);
    if (p->had_error) { node_free(nd); return NULL; }

    skip_newlines(p);
    expect(p, TOK_INDENT);
    if (p->had_error) { node_free(nd); return NULL; }
    skip_newlines(p);

    while (!check(p, TOK_DEDENT) && !check(p, TOK_EOF) && !p->had_error) {
        skip_newlines(p);
        if (check(p, TOK_DEDENT) || check(p, TOK_EOF)) break;

        if (!check(p, TOK_STEP)) {
            /* skip unexpected */
            advance(p);
            continue;
        }
        advance(p); /* consume 'step' */

        int idx = nd->as.pipeline_def.step_count;
        if (idx >= 16) { advance(p); continue; }

        Token* sname = peek(p, 0);
        if (sname->kind == TOK_IDENT) {
            snprintf(nd->as.pipeline_def.step_names[idx], 64, "%.63s", sname->text);
            advance(p);
        }
        expect(p, TOK_COLON);
        if (p->had_error) break;
        nd->as.pipeline_def.step_funcs[idx] = parse_expr(p);
        nd->as.pipeline_def.step_count++;
        skip_newlines(p);
    }

    expect(p, TOK_DEDENT);
    return nd;
}

/* =========================================================
 * parse_test_block — test "desc": body
 * ========================================================= */
static ASTNode* parse_test_block(Parser* p) {
    Token* tok = advance(p); /* consume TOK_TEST_KW */
    ASTNode* nd = node_new(ND_TEST_BLOCK, tok->line, tok->col);
    if (!nd) return NULL;
    nodelist_init(&nd->as.test_block.body);
    nd->as.test_block.desc[0] = '\0';

    if (check(p, TOK_STR_LIT)) {
        Token* dt = advance(p);
        const char* src = dt->data.c_code ? dt->data.c_code : dt->text;
        snprintf(nd->as.test_block.desc, 256, "%.255s", src);
    }

    expect(p, TOK_COLON);
    if (p->had_error) { node_free(nd); return NULL; }
    nd->as.test_block.body = parse_block(p);
    return nd;
}

/* =========================================================
 * parse_object_def — object Name: INDENT dim ... predict ...: body DEDENT
 * ========================================================= */

static ASTNode* parse_object_def(Parser* p) {
    Token* tok = advance(p); /* consume TOK_OBJECT_KW */
    ASTNode* nd = node_new(ND_OBJECT_DEF, tok->line, tok->col);
    if (!nd) return NULL;
    nd->as.object_def.dim_count = 0;
    nd->as.object_def.predict_duration = NULL;
    nd->as.object_def.predict_step = NULL;
    nodelist_init(&nd->as.object_def.predict_body);

    /* name */
    Token* name_tok = peek(p, 0);
    if (name_tok->kind == TOK_IDENT) {
        snprintf(nd->as.object_def.name, 64, "%.63s", name_tok->text);
        advance(p);
    } else {
        parse_error(p, "line %d:%d: expected object name", name_tok->line, name_tok->col);
        node_free(nd); return NULL;
    }

    expect(p, TOK_COLON);
    if (p->had_error) { node_free(nd); return NULL; }

    skip_newlines(p);
    expect(p, TOK_INDENT);
    if (p->had_error) { node_free(nd); return NULL; }
    skip_newlines(p);

    while (!check(p, TOK_DEDENT) && !check(p, TOK_EOF) && !p->had_error) {
        skip_newlines(p);
        if (check(p, TOK_DEDENT) || check(p, TOK_EOF)) break;

        Token* kw = peek(p, 0);

        /* dim [group_name] var_name = init_expr
         * If two consecutive IDENTs before '=', first is group, second is var.
         * If one IDENT before '=', it is the var_name (group defaults to "state"). */
        if (kw->kind == TOK_IDENT && strcmp(kw->text, "dim") == 0) {
            advance(p); /* consume 'dim' */
            Token* t0 = peek(p, 0);
            Token* t1 = peek(p, 1);
            Token* t2 = peek(p, 2);
            int idx = nd->as.object_def.dim_count;
            if (idx < 64 && t0->kind == TOK_IDENT && t1->kind == TOK_IDENT &&
                t2->kind == TOK_ASSIGN) {
                /* dim group var = expr */
                snprintf(nd->as.object_def.dims[idx].group, 32, "%.31s", t0->text);
                advance(p); /* consume group */
                snprintf(nd->as.object_def.dims[idx].var_name, 64, "%.63s", t1->text);
                advance(p); /* consume var */
                expect(p, TOK_ASSIGN);
                if (p->had_error) { node_free(nd); return NULL; }
                nd->as.object_def.dims[idx].init_expr = parse_expr(p);
                nd->as.object_def.dim_count++;
            } else if (idx < 64 && t0->kind == TOK_IDENT && t1->kind == TOK_ASSIGN) {
                /* dim var = expr */
                strncpy(nd->as.object_def.dims[idx].group, "state", 31);
                snprintf(nd->as.object_def.dims[idx].var_name, 64, "%.63s", t0->text);
                advance(p); /* consume var */
                expect(p, TOK_ASSIGN);
                if (p->had_error) { node_free(nd); return NULL; }
                nd->as.object_def.dims[idx].init_expr = parse_expr(p);
                nd->as.object_def.dim_count++;
            } else {
                parse_error(p, "line %d: expected 'dim [group] var_name = expr'", kw->line);
                break;
            }
        }
        /* predict for <duration> step <step_size>: body  OR  predict <expr>, <expr>: body */
        else if (kw->kind == TOK_IDENT && strcmp(kw->text, "predict") == 0) {
            advance(p); /* consume 'predict' */
            /* skip optional 'for' keyword */
            if (check(p, TOK_FOR)) advance(p);
            nd->as.object_def.predict_duration = parse_expr(p);
            if (p->had_error) { node_free(nd); return NULL; }
            /* skip optional 'step' keyword, comma, or 'seconds' soft keyword */
            if (check(p, TOK_STEP)) advance(p);
            else if (check(p, TOK_IDENT) && strcmp(peek(p, 0)->text, "step") == 0) advance(p);
            if (check(p, TOK_COMMA)) advance(p);
            if (check(p, TOK_IDENT) && strcmp(peek(p, 0)->text, "seconds") == 0) advance(p);
            if (check(p, TOK_COMMA)) advance(p);
            nd->as.object_def.predict_step = parse_expr(p);
            if (p->had_error) { node_free(nd); return NULL; }
            expect(p, TOK_COLON);
            if (p->had_error) { node_free(nd); return NULL; }
            nd->as.object_def.predict_body = parse_block(p);
        }
        else {
            /* skip unknown line */
            while (!check(p, TOK_NEWLINE) && !check(p, TOK_DEDENT) && !check(p, TOK_EOF))
                advance(p);
        }

        skip_newlines(p);
    }

    expect(p, TOK_DEDENT);
    return nd;
}

/* =========================================================
 * parse_show_stmt — show ObjectName [as "alias"]
 * ========================================================= */

static ASTNode* parse_show_stmt(Parser* p) {
    Token* tok = advance(p); /* consume TOK_SHOW_KW */
    ASTNode* nd = node_new(ND_SHOW_STMT, tok->line, tok->col);
    if (!nd) return NULL;
    nd->as.show_stmt.object_name[0] = '\0';
    nd->as.show_stmt.alias[0] = '\0';
    nd->as.show_stmt.label[0] = '\0';
    nodelist_init(&nd->as.show_stmt.exprs);

    /* Determine which form this is:
     *   New expression-list form: show <expr> [, <expr>]* [as "label"]
     *     - triggered when NOT just a bare IDENT followed by newline/as/eof
     *   Legacy object form:       show ObjectName [as "alias"]
     *     - triggered when token is IDENT and next is newline/as/eof
     *
     * We detect new form if the current token is a non-IDENT expression
     * start, OR if it is an IDENT but followed by an operator/comma/etc.
     * The simplest heuristic: if next token after potential IDENT is
     * COMMA, operator, LPAREN, or DOT — it is an expression.
     */
    Token* t0 = peek(p, 0);
    Token* t1 = peek(p, 1);

    int is_expr_form = 0;
    if (t0->kind != TOK_IDENT) {
        /* starts with non-IDENT: must be expr form */
        is_expr_form = 1;
    } else {
        /* IDENT: check next token */
        if (t1->kind == TOK_COMMA   || t1->kind == TOK_PLUS    ||
            t1->kind == TOK_MINUS   || t1->kind == TOK_STAR    ||
            t1->kind == TOK_SLASH   || t1->kind == TOK_LPAREN  ||
            t1->kind == TOK_DOT     || t1->kind == TOK_LBRACKET) {
            is_expr_form = 1;
        }
        /* also treat as expr form if it's a literal (int, float, str) */
    }

    if (is_expr_form ||
        t0->kind == TOK_INT_LIT || t0->kind == TOK_FLOAT_LIT ||
        t0->kind == TOK_STR_LIT || t0->kind == TOK_TRUE || t0->kind == TOK_FALSE) {
        /* Expression-list form */
        ASTNode* first = parse_expr(p);
        if (first) nodelist_push(&nd->as.show_stmt.exprs, first);
        while (check(p, TOK_COMMA) && !p->had_error) {
            advance(p); /* consume comma */
            /* If next token is 'as', stop */
            if (check(p, TOK_AS)) break;
            ASTNode* e = parse_expr(p);
            if (e) nodelist_push(&nd->as.show_stmt.exprs, e);
        }
        /* optional: as "label" */
        if (check(p, TOK_AS)) {
            advance(p); /* consume 'as' */
            Token* label_tok = peek(p, 0);
            if (label_tok->kind == TOK_STR_LIT) {
                const char* src = label_tok->data.c_code ? label_tok->data.c_code : label_tok->text;
                snprintf(nd->as.show_stmt.label, 64, "%.63s", src);
                nd->as.show_stmt.label[63] = '\0';
                advance(p);
            } else if (label_tok->kind == TOK_IDENT) {
                snprintf(nd->as.show_stmt.label, 64, "%.63s", label_tok->text);
                nd->as.show_stmt.label[63] = '\0';
                advance(p);
            }
        }
    } else {
        /* Legacy object form: show ObjectName [as "alias"] */
        if (t0->kind == TOK_IDENT) {
            snprintf(nd->as.show_stmt.object_name, 64, "%.63s", t0->text);
            advance(p);
        }
        if (check(p, TOK_AS)) {
            advance(p); /* consume 'as' */
            Token* alias_tok = peek(p, 0);
            if (alias_tok->kind == TOK_STR_LIT) {
                const char* src = alias_tok->data.c_code ? alias_tok->data.c_code : alias_tok->text;
                snprintf(nd->as.show_stmt.alias, 128, "%.127s", src);
                advance(p);
            } else if (alias_tok->kind == TOK_IDENT) {
                snprintf(nd->as.show_stmt.alias, 128, "%.127s", alias_tok->text);
                advance(p);
            }
        }
    }

    return nd;
}

/* =========================================================
 * parse_predict_loop — predict <duration> [seconds] [,] step <step>: body
 * ========================================================= */

static ASTNode* parse_predict_loop(Parser* p) {
    Token* tok = advance(p); /* consume TOK_PREDICT */
    ASTNode* nd = node_new(ND_PREDICT_LOOP, tok->line, tok->col);
    if (!nd) return NULL;
    nd->as.predict_loop.duration  = NULL;
    nd->as.predict_loop.step_size = NULL;
    nodelist_init(&nd->as.predict_loop.body);

    /* parse duration expression */
    nd->as.predict_loop.duration = parse_expr(p);
    if (p->had_error) { node_free(nd); return NULL; }

    /* optional time-unit soft keyword: seconds / second / ms / s */
    if (check(p, TOK_SECONDS)) {
        advance(p);
    } else if (peek(p, 0)->kind == TOK_IDENT &&
               (strcmp(peek(p, 0)->text, "second") == 0 ||
                strcmp(peek(p, 0)->text, "ms")     == 0 ||
                strcmp(peek(p, 0)->text, "s")      == 0)) {
        advance(p);
    }

    /* optional comma */
    if (check(p, TOK_COMMA)) advance(p);

    /* 'step' keyword (TOK_STEP or identifier "step") */
    if (check(p, TOK_STEP)) {
        advance(p);
    } else if (peek(p, 0)->kind == TOK_IDENT && strcmp(peek(p, 0)->text, "step") == 0) {
        advance(p);
    } else {
        parse_error(p, "line %d:%d: expected 'step' in predict statement",
                    peek(p, 0)->line, peek(p, 0)->col);
        node_free(nd); return NULL;
    }

    /* parse step expression */
    nd->as.predict_loop.step_size = parse_expr(p);
    if (p->had_error) { node_free(nd); return NULL; }

    /* colon */
    expect(p, TOK_COLON);
    if (p->had_error) { node_free(nd); return NULL; }

    /* body block */
    nd->as.predict_loop.body = parse_block(p);
    return nd;
}

/* =========================================================
 * parse_observe_block — observe: body
 * ========================================================= */

static ASTNode* parse_observe_block(Parser* p) {
    Token* tok = advance(p); /* consume TOK_OBSERVE_KW */
    ASTNode* nd = node_new(ND_OBSERVE_BLOCK, tok->line, tok->col);
    if (!nd) return NULL;
    nodelist_init(&nd->as.observe_block.body);
    expect(p, TOK_COLON);
    if (p->had_error) { node_free(nd); return NULL; }
    nd->as.observe_block.body = parse_block(p);
    return nd;
}

/* =========================================================
 * parse_enum_def — enum Name: INDENT VAR1 \n VAR2 ... DEDENT
 * ========================================================= */

static ASTNode* parse_enum_def(Parser* p) {
    Token* tok = advance(p); /* consume TOK_ENUM */
    ASTNode* nd = node_new(ND_ENUM_DEF, tok->line, tok->col);
    if (!nd) return NULL;
    nd->as.enum_def.variant_count = 0;

    /* Name */
    Token* name_tok = peek(p, 0);
    if (name_tok->kind != TOK_IDENT) {
        parse_error(p, "line %d: expected enum name after 'enum'", tok->line);
        node_free(nd);
        return NULL;
    }
    snprintf(nd->as.enum_def.name, 64, "%.63s", name_tok->text);
    nd->as.enum_def.name[63] = '\0';
    advance(p); /* consume name */

    /* Colon */
    if (!expect(p, TOK_COLON)) { node_free(nd); return NULL; }

    /* Indented block of identifiers */
    skip_newlines(p);
    if (!expect(p, TOK_INDENT)) { node_free(nd); return NULL; }
    skip_newlines(p);

    while (!check(p, TOK_DEDENT) && !check(p, TOK_EOF) && !p->had_error) {
        skip_newlines(p);
        if (check(p, TOK_DEDENT) || check(p, TOK_EOF)) break;
        Token* vt = peek(p, 0);
        if (vt->kind == TOK_IDENT) {
            int vi = nd->as.enum_def.variant_count;
            if (vi < 32) {
                snprintf(nd->as.enum_def.variants[vi], 64, "%.63s", vt->text);
                nd->as.enum_def.variants[vi][63] = '\0';
                nd->as.enum_def.field_counts[vi] = 0;
                advance(p); /* consume variant name */
                /* Optional payload: Variant(field1, field2, ...) */
                if (match(p, TOK_LPAREN)) {
                    int fc = 0;
                    while (!check(p, TOK_RPAREN) && !check(p, TOK_EOF) && !p->had_error) {
                        Token* ft = peek(p, 0);
                        if (ft->kind == TOK_IDENT && fc < 4) {
                            snprintf(nd->as.enum_def.fields[vi][fc], 32, "%.31s", ft->text);
                            nd->as.enum_def.fields[vi][fc][31] = '\0';
                            fc++;
                            advance(p);
                        } else break;
                        if (!match(p, TOK_COMMA)) break;
                    }
                    expect(p, TOK_RPAREN);
                    nd->as.enum_def.field_counts[vi] = fc;
                }
                nd->as.enum_def.variant_count++;
            } else {
                advance(p); /* skip if over 32 variants */
            }
        } else {
            advance(p); /* skip unexpected token */
        }
        skip_newlines(p);
    }
    expect(p, TOK_DEDENT);
    return nd;
}

/* =========================================================
 * Statement dispatcher
 * ========================================================= */

static ASTNode* parse_stmt_body(Parser* p);
static ASTNode* parse_stmt(Parser* p) {
    if (++p->depth > PARSE_MAX_DEPTH) {
        parse_error(p, "statement nested too deeply (exceeded %d levels)", PARSE_MAX_DEPTH);
        p->depth--;
        return NULL;
    }
    ASTNode* r = parse_stmt_body(p);
    p->depth--;
    return r;
}
static ASTNode* parse_stmt_body(Parser* p) {
    skip_newlines(p);
    Token* cur = peek(p, 0);

    /* Centralized soft-keyword guard: many noun-like keywords (var, at, expect,
     * object, on, observe, step, is, show, predict, ...) are also natural
     * variable names.  When one appears in an unambiguous value position --
     * immediately followed by an assignment, an attribute access ('.'), or an
     * index ('[') -- parse it as an ordinary assignment/expression rather than
     * its keyword construct.  These positions never occur in the keyword roles
     * (e.g. `var x`, `on change`, `object Name:` are followed by IDENT/':'),
     * so this is safe and fixes the whole "reserved word as variable" class. */
    {
        TokKind k = cur->kind;
        int is_soft = (k == TOK_VAR_KW || k == TOK_AT_KW || k == TOK_EXPECT ||
                       k == TOK_SUPER_KW || k == TOK_OBJECT_KW || k == TOK_SHOW_KW ||
                       k == TOK_PREDICT || k == TOK_SECONDS || k == TOK_EMIT ||
                       k == TOK_OBSERVE_KW || k == TOK_ON || k == TOK_AGENT ||
                       k == TOK_REFLECT || k == TOK_SPAWN || k == TOK_LOOP ||
                       k == TOK_THINK || k == TOK_DRIFT || k == TOK_WHEN ||
                       k == TOK_PIPELINE || k == TOK_STEP || k == TOK_TEST_KW ||
                       k == TOK_IS);
        if (is_soft) {
            TokKind n = peek(p, 1)->kind;
            if (n == TOK_ASSIGN || n == TOK_PLUS_ASSIGN || n == TOK_MINUS_ASSIGN ||
                n == TOK_STAR_ASSIGN || n == TOK_WALRUS ||
                n == TOK_DOT || n == TOK_LBRACKET) {
                return parse_assignment_or_expr(p);
            }
        }
    }

    /* `assert <expr>` and `assert <expr>, <msg>` as a statement.
     * `assert` is a builtin function, so bare `assert cond` (no parens) used to
     * be a silent no-op (it just loaded the function value and discarded it).
     * Here we desugar statement-position `assert` into a CALL to the assert()
     * builtin so it actually enforces — in interpreter, VM, and C backends at
     * once. `assert(cond)` flows through unchanged (expr parses as `(cond)`).
     * Guard: `assert = x` (assert used as a variable) falls through to normal
     * assignment parsing. */
    if (cur->kind == TOK_IDENT && strcmp(cur->text, "assert") == 0 &&
        peek(p, 1)->kind != TOK_LPAREN &&     /* assert(...) stays a normal call */
        peek(p, 1)->kind != TOK_ASSIGN && peek(p, 1)->kind != TOK_WALRUS &&
        peek(p, 1)->kind != TOK_DOT &&        /* assert.x — attribute on a value */
        peek(p, 1)->kind != TOK_LBRACKET) {   /* assert[i] — index on a value */
        Token* atok = advance(p);                 /* consume 'assert' */
        ASTNode* callee = node_new(ND_IDENT, atok->line, atok->col);
        if (!callee) return NULL;
        snprintf(callee->as.ident.name, 64, "assert");
        ASTNode* call = node_new(ND_CALL, atok->line, atok->col);
        if (!call) { node_free(callee); return NULL; }
        call->as.call.callee = callee;
        nodelist_init(&call->as.call.args);
        ASTNode* cond = parse_expr(p);
        if (cond) nodelist_push(&call->as.call.args, cond);
        if (match(p, TOK_COMMA)) {
            ASTNode* msg = parse_expr(p);
            if (msg) nodelist_push(&call->as.call.args, msg);
        }
        ASTNode* stmt = node_new(ND_EXPR_STMT, atok->line, atok->col);
        if (!stmt) { node_free(call); return NULL; }
        stmt->as.expr_stmt.expr = call;
        return stmt;
    }

    switch (cur->kind) {
        case TOK_IF:      return parse_if(p);
        case TOK_WAVE_IF: return parse_wave_if(p);
        case TOK_FOR:     return parse_for(p);
        case TOK_WHILE:   return parse_while(p);
        case TOK_MATCH:   return parse_match(p);
        case TOK_TRY:     return parse_try(p);
        case TOK_WITH:    return parse_with(p);
        case TOK_BREAK: {
            Token* t = advance(p);
            return node_new(ND_BREAK, t->line, t->col);
        }
        case TOK_CONTINUE: {
            Token* t = advance(p);
            return node_new(ND_CONTINUE, t->line, t->col);
        }
        case TOK_RETURN:  return parse_return(p);
        case TOK_YIELD: {
            Token* ytok = advance(p);
            ASTNode* ynd = node_new(ND_YIELD, ytok->line, ytok->col);
            if (!ynd) return NULL;
            ynd->as.yield_stmt.value = NULL;
            if (!check(p, TOK_NEWLINE) && !check(p, TOK_DEDENT) && !check(p, TOK_EOF)
                && !check(p, TOK_SEMICOLON)) {
                ynd->as.yield_stmt.value = parse_expr(p);
            }
            return ynd;
        }
        case TOK_REQUIRES: {
            /* requires cap1, cap2, cap3  — list of capability names
             * (identifiers).  Multiple `requires` lines in a file UNION
             * their caps (each declaration adds to the active set).  An
             * unknown cap name is a parser warning (not an error) so typos
             * surface visibly but don't prevent experimentation.        */
            Token* rtok = advance(p);
            ASTNode* rnd = node_new(ND_REQUIRES, rtok->line, rtok->col);
            if (!rnd) return NULL;
            rnd->as.requires_stmt.cap_count = 0;
            while (check(p, TOK_IDENT) || check(p, TOK_STAR)) {
                if (rnd->as.requires_stmt.cap_count >= 16) {
                    advance(p);
                    if (match(p, TOK_COMMA)) continue;
                    break;
                }
                Token* nm = advance(p);
                const char* n = (nm->kind == TOK_STAR) ? "*" : nm->text;
                if (!cap_is_known(n)) {
                    fprintf(stderr,
                        "[SPECTRA] warning (line %d): `requires %s` — '%s' is not a "
                        "known capability (typo? available: io, net, exec, env, "
                        "cortex, ffi, memory, trust_admin, *)\n",
                        rtok->line, n, n);
                }
                snprintf(rnd->as.requires_stmt.caps[rnd->as.requires_stmt.cap_count], 32, "%.31s", n);
                rnd->as.requires_stmt.caps[rnd->as.requires_stmt.cap_count][31] = '\0';
                rnd->as.requires_stmt.cap_count++;
                if (!match(p, TOK_COMMA)) break;
            }
            return rnd;
        }
        case TOK_RAISE: {
            Token* rtok = advance(p);
            ASTNode* rnd = node_new(ND_RAISE, rtok->line, rtok->col);
            if (!rnd) return NULL;
            rnd->as.raise_stmt.expr = parse_expr(p);
            return rnd;
        }
        case TOK_IMPORT:  return parse_import(p);
        case TOK_FROM:    return parse_from_import(p);
        case TOK_PROBABILISTIC: {
            /* probabilistic func name(): ... */
            advance(p); /* consume 'probabilistic' */
            char empty[8][32];
            memset(empty, 0, sizeof(empty));
            if (!check(p, TOK_FUNC)) {
                parse_error(p, "line %d:%d: 'probabilistic' must be followed by 'func'",
                            cur->line, cur->col);
                return NULL;
            }
            return parse_func(p, 0, empty, 0, 1);
        }
        case TOK_ASYNC: {
            /* async func name(): ...   OR   async for x in channel: ... */
            advance(p); /* consume 'async' */
            if (check(p, TOK_FOR)) {
                ASTNode* afor = parse_for(p);
                if (afor) afor->as.for_stmt.is_async = 1;
                return afor;
            }
            char empty_a[8][32];
            memset(empty_a, 0, sizeof(empty_a));
            if (!check(p, TOK_FUNC)) {
                parse_error(p, "line %d:%d: 'async' must be followed by 'func' or 'for'",
                            cur->line, cur->col);
                return NULL;
            }
            ASTNode* afn = parse_func(p, 0, empty_a, 0, 0);
            if (afn) afn->as.func_def.is_async = 1;
            return afn;
        }
        case TOK_FUNC: {
            char empty[8][32];
            memset(empty, 0, sizeof(empty));
            return parse_func(p, 0, empty, 0, 0);
        }
        case TOK_STRUCT: {
            char empty[8][32];
            memset(empty, 0, sizeof(empty));
            return parse_struct(p, 0, empty);
        }
        case TOK_FREE: {
            advance(p);
            ASTNode* nd = node_new(ND_FREE, cur->line, cur->col);
            if (!nd) return NULL;
            expect(p, TOK_LPAREN);
            nd->as.free_stmt.target = parse_expr(p);
            expect(p, TOK_RPAREN);
            return nd;
        }
        case TOK_C_INLINE_START: {
            advance(p);
            ASTNode* nd = node_new(ND_C_INLINE, cur->line, cur->col);
            if (!nd) return NULL;
            nd->as.c_inline.code = cur->data.c_code; /* pointer from lexer */
            return nd;
        }
        case TOK_AGENT: {
            /* Soft keyword: agent definition only when followed by a name/colon.
             * "agent = ..." / "agent()" → treat 'agent' as an identifier. */
            Token* t1 = peek(p, 1);
            int is_def = 0;
            if (t1->kind == TOK_STR_LIT) {
                is_def = 1;                        /* agent "Name": */
            } else if (t1->kind == TOK_IDENT) {
                is_def = (peek(p, 2)->kind == TOK_COLON); /* agent Name: */
            } else if (t1->kind == TOK_COLON) {
                is_def = 1;                        /* agent: (anonymous) */
            }
            if (is_def) return parse_agent(p);
            return parse_assignment_or_expr(p);    /* 'agent' as variable name */
        }
        case TOK_REFLECT: return parse_reflect(p);
        case TOK_SPAWN: {
            /* Soft keyword: spawn block only when followed by name: or just : */
            Token* t1 = peek(p, 1);
            int is_spawn = 0;
            if (t1->kind == TOK_COLON) {
                is_spawn = 1;                   /* spawn: */
            } else if (t1->kind == TOK_STR_LIT) {
                is_spawn = 1;                   /* spawn "name": */
            } else if (t1->kind == TOK_IDENT && peek(p, 2)->kind == TOK_COLON) {
                is_spawn = 1;                   /* spawn name: */
            }
            if (is_spawn) return parse_spawn(p);
            return parse_assignment_or_expr(p); /* spawn as variable name */
        }
        case TOK_LOOP: {
            Token* t1 = peek(p, 1);
            if (t1->kind == TOK_COLON) return parse_loop(p);
            return parse_assignment_or_expr(p);
        }
        case TOK_REPEAT: return parse_repeat(p);
        case TOK_THINK: {
            Token* t1 = peek(p, 1);
            int is_think = (t1->kind == TOK_COLON || t1->kind == TOK_STR_LIT ||
                           (t1->kind == TOK_IDENT && peek(p, 2)->kind == TOK_COLON));
            if (is_think) return parse_think(p);
            return parse_assignment_or_expr(p);
        }
        case TOK_EMIT: {
            Token* et = advance(p);
            ASTNode* nd = node_new(ND_EMIT_STMT, et->line, et->col);
            if (!nd) return NULL;
            if (!check(p, TOK_NEWLINE) && !check(p, TOK_DEDENT) && !check(p, TOK_EOF))
                nd->as.emit_stmt.expr = parse_expr(p);
            else
                nd->as.emit_stmt.expr = node_new(ND_NULL_LIT, et->line, et->col);
            return nd;
        }
        case TOK_DRIFT: {
            /* soft keyword: drift name = expr */
            Token* dt = advance(p); /* consume 'drift' */
            Token* nt = peek(p, 0);
            if (nt->kind == TOK_IDENT) {
                ASTNode* nd = node_new(ND_DRIFT_DEF, dt->line, dt->col);
                if (!nd) return NULL;
                snprintf(nd->as.drift_def.name, 64, "%.63s", nt->text);
                advance(p); /* consume name */
                expect(p, TOK_ASSIGN);
                if (p->had_error) { node_free(nd); return NULL; }
                nd->as.drift_def.init_val = parse_expr(p);
                return nd;
            }
            /* Not a drift def — treat 'drift' as ident in expression */
            p->pos--; /* unconsume 'drift' */
            return parse_assignment_or_expr(p);
        }
        case TOK_WHEN: return parse_when(p);
        case TOK_PIPELINE: return parse_pipeline(p);
        case TOK_TEST_KW: return parse_test_block(p);
        case TOK_OBJECT_KW: return parse_object_def(p);
        case TOK_SHOW_KW:   return parse_show_stmt(p);
        case TOK_ENUM:      return parse_enum_def(p);
        case TOK_PREDICT:   return parse_predict_loop(p);
        case TOK_OBSERVE_KW: {
            /* observe: block — only treat as observe block when next is ':' */
            Token* t1 = peek(p, 1);
            if (t1->kind == TOK_COLON || t1->kind == TOK_NEWLINE) {
                return parse_observe_block(p);
            }
            return parse_assignment_or_expr(p); /* observe as variable name */
        }
        case TOK_VAR_KW:
            /* 'var' is an optional declaration prefix (var x = 5).  But if it
             * is used as a variable name itself (var = 5, var(...), var.x,
             * var[...]), parse it as an ordinary assignment/expression. */
            {
                Token* nxt = peek(p, 1);
                if (nxt->kind == TOK_ASSIGN || nxt->kind == TOK_PLUS_ASSIGN ||
                    nxt->kind == TOK_MINUS_ASSIGN || nxt->kind == TOK_STAR_ASSIGN ||
                    nxt->kind == TOK_LPAREN || nxt->kind == TOK_LBRACKET ||
                    nxt->kind == TOK_DOT) {
                    return parse_assignment_or_expr(p);
                }
                advance(p);  /* discard 'var', parse rest as statement */
                return parse_stmt(p);
            }
        case TOK_SUPER_KW:
            {
                Token* nxt = peek(p, 1);
                if (nxt->kind == TOK_ASSIGN || nxt->kind == TOK_PLUS_ASSIGN ||
                    nxt->kind == TOK_MINUS_ASSIGN || nxt->kind == TOK_STAR_ASSIGN ||
                    nxt->kind == TOK_LPAREN || nxt->kind == TOK_LBRACKET ||
                    nxt->kind == TOK_DOT) {
                    return parse_assignment_or_expr(p);
                }
                advance(p);  /* discard 'super', parse rest as statement */
                return parse_stmt(p);
            }
        case TOK_EXPECT: {
            /* 'expect <cond>' is a test assertion, but 'expect = ...' /
             * 'expect(...)' uses it as a variable name. */
            Token* nxt = peek(p, 1);
            if (nxt->kind == TOK_ASSIGN || nxt->kind == TOK_PLUS_ASSIGN ||
                nxt->kind == TOK_MINUS_ASSIGN || nxt->kind == TOK_STAR_ASSIGN ||
                nxt->kind == TOK_LPAREN || nxt->kind == TOK_LBRACKET ||
                nxt->kind == TOK_DOT) {
                return parse_assignment_or_expr(p);
            }
            Token* et = advance(p);
            ASTNode* nd = node_new(ND_EXPECT_STMT, et->line, et->col);
            if (!nd) return NULL;
            nd->as.expect_stmt.expr = parse_expr(p);
            return nd;
        }
        case TOK_ON: {
            /* on change <var>: body */
            Token* t1 = peek(p, 1);
            Token* t2 = peek(p, 2);
            if (t1->kind == TOK_IDENT && strcmp(t1->text, "change") == 0 &&
                t2->kind == TOK_IDENT) {
                Token* on_tok = advance(p); /* consume 'on' */
                advance(p); /* consume 'change' */
                Token* var_tok = advance(p); /* consume var name */
                ASTNode* nd = node_new(ND_ON_CHANGE, on_tok->line, on_tok->col);
                if (!nd) return NULL;
                snprintf(nd->as.on_change.var_name, 64, "%.63s", var_tok->text);
                nodelist_init(&nd->as.on_change.body);
                expect(p, TOK_COLON);
                if (p->had_error) { node_free(nd); return NULL; }
                nd->as.on_change.body = parse_block(p);
                return nd;
            }
            /* Otherwise fall through to expression */
            return parse_assignment_or_expr(p);
        }
        case TOK_NEWLINE:
        case TOK_SEMICOLON:
            advance(p);
            return NULL; /* empty statement — caller loops */
        default:
            return parse_assignment_or_expr(p);
    }
}

/* =========================================================
 * Top-level: handles decorators then func/struct/stmt
 * ========================================================= */

static ASTNode* parse_top_level(Parser* p) {
    skip_newlines(p);
    if (check(p, TOK_EOF)) return NULL;

    /* collect decorators */
    int dec_count = 0;
    char decorators[8][32];
    memset(decorators, 0, sizeof(decorators));

    while (check(p, TOK_DECORATOR) && dec_count < 8) {
        Token* dt = advance(p);
        snprintf(decorators[dec_count++], 32, "%.31s", dt->data.dec_name);
        skip_newlines(p);
    }

    if (check(p, TOK_PROBABILISTIC)) {
        Token* ptok = advance(p); /* consume 'probabilistic' */
        if (!check(p, TOK_FUNC)) {
            parse_error(p, "line %d:%d: 'probabilistic' must be followed by 'func'",
                        ptok->line, ptok->col);
            return NULL;
        }
        return parse_func(p, dec_count, decorators, 0, 1);
    }
    if (check(p, TOK_ASYNC)) {
        Token* atok = advance(p); /* consume 'async' */
        if (check(p, TOK_FOR)) {
            ASTNode* afor = parse_for(p);
            if (afor) afor->as.for_stmt.is_async = 1;
            return afor;
        }
        if (!check(p, TOK_FUNC)) {
            parse_error(p, "line %d:%d: 'async' must be followed by 'func' or 'for'",
                        atok->line, atok->col);
            return NULL;
        }
        ASTNode* afn = parse_func(p, dec_count, decorators, 0, 0);
        if (afn) afn->as.func_def.is_async = 1;
        return afn;
    }
    if (check(p, TOK_FUNC))
        return parse_func(p, dec_count, decorators, 0, 0);
    if (check(p, TOK_STRUCT))
        return parse_struct(p, dec_count, decorators);

    /* if decorators were collected but no func/struct follows, error */
    if (dec_count > 0) {
        Token* cur = peek(p, 0);
        parse_error(p, "line %d:%d: decorator must precede 'func' or 'struct'",
                    cur->line, cur->col);
        return NULL;
    }

    return parse_stmt(p);
}

/* =========================================================
 * Expression parsing — precedence climbing
 * ========================================================= */

static ASTNode* parse_expr_body(Parser* p);
static ASTNode* parse_expr(Parser* p) {
    if (++p->depth > PARSE_MAX_DEPTH) {
        parse_error(p, "expression nested too deeply (exceeded %d levels)", PARSE_MAX_DEPTH);
        p->depth--;
        return NULL;
    }
    ASTNode* r = parse_expr_body(p);
    p->depth--;
    return r;
}
static ASTNode* parse_expr_body(Parser* p) {
    return parse_or_expr(p);
}

/* Level 1: or */
static ASTNode* parse_or_expr(Parser* p) {
    ASTNode* left = parse_and_expr(p);
    while (!p->had_error && check(p, TOK_OR)) {
        Token* op = advance(p);
        ASTNode* right = parse_and_expr(p);
        ASTNode* nd = node_new(ND_BINARY, op->line, op->col);
        if (!nd) return left;
        strcpy(nd->as.binary.op, "or");
        nd->as.binary.left  = left;
        nd->as.binary.right = right;
        left = nd;
    }
    return left;
}

/* Level 2: and */
static ASTNode* parse_and_expr(Parser* p) {
    ASTNode* left = parse_not_expr(p);
    while (!p->had_error && check(p, TOK_AND)) {
        Token* op = advance(p);
        ASTNode* right = parse_not_expr(p);
        ASTNode* nd = node_new(ND_BINARY, op->line, op->col);
        if (!nd) return left;
        strcpy(nd->as.binary.op, "and");
        nd->as.binary.left  = left;
        nd->as.binary.right = right;
        left = nd;
    }
    return left;
}

/* Level 3: not */
static ASTNode* parse_not_expr(Parser* p) {
    if (check(p, TOK_NOT)) {
        Token* op = advance(p);
        ASTNode* operand = parse_not_expr(p);
        ASTNode* nd = node_new(ND_UNARY, op->line, op->col);
        if (!nd) return operand;
        strcpy(nd->as.unary.op, "not");
        nd->as.unary.operand = operand;
        return nd;
    }
    return parse_comparison(p);
}

/* Level 4: ==, !=, <, >, <=, >=, ~=, in, not in */
static ASTNode* parse_comparison(Parser* p) {
    ASTNode* left = parse_pipe_expr(p);
    while (!p->had_error) {
        Token* cur = peek(p, 0);
        const char* op_str = NULL;
        switch (cur->kind) {
            case TOK_EQ:       op_str = "=="; break;
            case TOK_NEQ:      op_str = "!="; break;
            case TOK_LT:       op_str = "<";  break;
            case TOK_GT:       op_str = ">";  break;
            case TOK_LTE:      op_str = "<="; break;
            case TOK_GTE:      op_str = ">="; break;
            case TOK_FUZZY_EQ: op_str = "~="; break;
            case TOK_IN:       op_str = "in"; break;
            case TOK_NOT: {
                /* not in */
                if (peek(p, 1)->kind == TOK_IN) {
                    advance(p); /* consume 'not' */
                    advance(p); /* consume 'in' */
                    ASTNode* right = parse_pipe_expr(p);
                    ASTNode* nd = node_new(ND_BINARY, cur->line, cur->col);
                    if (!nd) return left;
                    strcpy(nd->as.binary.op, "ni");
                    nd->as.binary.left  = left;
                    nd->as.binary.right = right;
                    left = nd;
                    continue;
                }
                break;
            }
            case TOK_IS: {
                advance(p); /* consume 'is' */
                const char* is_op = "is";
                if (peek(p, 0)->kind == TOK_NOT) {
                    advance(p); /* consume 'not' */
                    is_op = "isn";
                }
                ASTNode* right = parse_pipe_expr(p);
                ASTNode* nd = node_new(ND_BINARY, cur->line, cur->col);
                if (!nd) return left;
                snprintf(nd->as.binary.op, sizeof(nd->as.binary.op), "%s", is_op);
                nd->as.binary.left  = left;
                nd->as.binary.right = right;
                left = nd;
                continue;
            }
            default: break;
        }
        if (!op_str) break;
        Token* op = advance(p);
        ASTNode* right = parse_pipe_expr(p);
        ASTNode* nd = node_new(ND_BINARY, op->line, op->col);
        if (!nd) return left;
        strncpy(nd->as.binary.op, op_str, 3);
        nd->as.binary.left  = left;
        nd->as.binary.right = right;
        left = nd;

        /* Chained comparison: a < b < c < d  →  AND(AND(a<b, b<c), c<d)
         * After building the first cmp, if the next token is also a comparison
         * operator we enter an inner loop that keeps chaining.  `prev_right`
         * tracks the shared middle operand (duplicated as a simple node). */
        {
            ASTNode* prev_right = right; /* the RHS of the cmp we just built */
            while (!p->had_error) {
                Token* nxt = peek(p, 0);
                int next_is_cmp = (nxt->kind == TOK_EQ || nxt->kind == TOK_NEQ ||
                                   nxt->kind == TOK_LT || nxt->kind == TOK_GT  ||
                                   nxt->kind == TOK_LTE || nxt->kind == TOK_GTE);
                if (!next_is_cmp) break;

                /* duplicate prev_right for the left side of the next cmp */
                ASTNode* dup = NULL;
                if (prev_right->kind == ND_IDENT) {
                    dup = node_new(ND_IDENT, prev_right->line, prev_right->col);
                    if (dup) strncpy(dup->as.ident.name, prev_right->as.ident.name, 63);
                } else if (prev_right->kind == ND_INT_LIT) {
                    dup = node_new(ND_INT_LIT, prev_right->line, prev_right->col);
                    if (dup) {
                        dup->as.int_lit.value = prev_right->as.int_lit.value;
                        if (prev_right->as.int_lit.big)
                            dup->as.int_lit.big = strdup(prev_right->as.int_lit.big);
                    }
                } else if (prev_right->kind == ND_FLOAT_LIT) {
                    dup = node_new(ND_FLOAT_LIT, prev_right->line, prev_right->col);
                    if (dup) dup->as.float_lit.value = prev_right->as.float_lit.value;
                }
                if (!dup) break; /* can't chain non-simple expr — stop here safely */

                const char* op2_str = NULL;
                switch (nxt->kind) {
                    case TOK_EQ:  op2_str = "=="; break;
                    case TOK_NEQ: op2_str = "!="; break;
                    case TOK_LT:  op2_str = "<";  break;
                    case TOK_GT:  op2_str = ">";  break;
                    case TOK_LTE: op2_str = "<="; break;
                    case TOK_GTE: op2_str = ">="; break;
                    default: break;
                }
                if (!op2_str) { node_free(dup); break; }

                Token* op2 = advance(p);
                ASTNode* rhs2 = parse_pipe_expr(p);
                ASTNode* cmp2 = node_new(ND_BINARY, op2->line, op2->col);
                if (!cmp2) { node_free(dup); if (rhs2) node_free(rhs2); break; }
                strncpy(cmp2->as.binary.op, op2_str, 3);
                cmp2->as.binary.left  = dup;
                cmp2->as.binary.right = rhs2;

                ASTNode* andnd = node_new(ND_BINARY, op2->line, op2->col);
                if (!andnd) { node_free(cmp2); break; }
                strcpy(andnd->as.binary.op, "and");
                andnd->as.binary.left  = left;
                andnd->as.binary.right = cmp2;
                left = andnd;
                prev_right = rhs2; /* advance pivot for next chain step */
            }
        }
    }
    return left;
}

/* Level 4.5: |> pipe operator */
static ASTNode* parse_pipe_expr(Parser* p) {
    ASTNode* left = parse_wave_ops(p);
    while (!p->had_error && check(p, TOK_PIPE)) {
        Token* op = advance(p);
        ASTNode* right = parse_wave_ops(p);
        /* Build: right(left) */
        ASTNode* call = node_new(ND_CALL, op->line, op->col);
        if (!call) return left;
        call->as.call.callee = right;
        nodelist_init(&call->as.call.args);
        nodelist_push(&call->as.call.args, left);
        left = call;
    }
    return left;
}

/* Level 5: wave ops ~>, <~, ><, <> */
static ASTNode* parse_wave_ops(Parser* p) {
    ASTNode* left = parse_additive(p);
    while (!p->had_error) {
        Token* cur = peek(p, 0);
        const char* op_str = NULL;
        switch (cur->kind) {
            case TOK_COLLAPSE:  op_str = "~>"; break;
            case TOK_SPREAD_OP: op_str = "<~"; break;
            case TOK_INTERFERE: op_str = "><"; break;
            case TOK_RESONATE:  op_str = "<>"; break;
            default: break;
        }
        if (!op_str) break;
        Token* op = advance(p);
        ASTNode* right = parse_additive(p);
        ASTNode* nd = node_new(ND_BINARY, op->line, op->col);
        if (!nd) return left;
        strncpy(nd->as.binary.op, op_str, 3);
        nd->as.binary.left  = left;
        nd->as.binary.right = right;
        left = nd;
    }
    return left;
}

/* Level 6: +, - */
static ASTNode* parse_additive(Parser* p) {
    ASTNode* left = parse_multiplicative(p);
    while (!p->had_error && (check(p, TOK_PLUS) || check(p, TOK_MINUS))) {
        Token* op = advance(p);
        ASTNode* right = parse_multiplicative(p);
        ASTNode* nd = node_new(ND_BINARY, op->line, op->col);
        if (!nd) return left;
        nd->as.binary.op[0] = (op->kind == TOK_PLUS) ? '+' : '-';
        nd->as.binary.op[1] = '\0';
        nd->as.binary.left  = left;
        nd->as.binary.right = right;
        left = nd;
    }
    return left;
}

/* Level 7: *, /, %, @ (matmul) */
static ASTNode* parse_multiplicative(Parser* p) {
    ASTNode* left = parse_power(p);
    while (!p->had_error) {
        Token* cur = peek(p, 0);
        const char* op_str = NULL;
        switch (cur->kind) {
            case TOK_STAR:       op_str = "*"; break;
            case TOK_SLASH:      op_str = "/"; break;
            case TOK_PERCENT:    op_str = "%"; break;
            case TOK_MATMUL_OP:  op_str = "@"; break;
            case TOK_FLOOR_DIV:  op_str = "//"; break;
            default: break;
        }
        if (!op_str) break;
        Token* op = advance(p);
        ASTNode* right = parse_power(p);
        ASTNode* nd = node_new(ND_BINARY, op->line, op->col);
        if (!nd) return left;
        strncpy(nd->as.binary.op, op_str, 3);
        nd->as.binary.left  = left;
        nd->as.binary.right = right;
        left = nd;
    }
    return left;
}

/* Level 8: ** (right-associative) */
static ASTNode* parse_power(Parser* p) {
    ASTNode* base = parse_unary(p);
    if (!p->had_error && check(p, TOK_POWER)) {
        Token* op = advance(p);
        ASTNode* exp = parse_power(p); /* right-associative recursion */
        ASTNode* nd = node_new(ND_BINARY, op->line, op->col);
        if (!nd) return base;
        strncpy(nd->as.binary.op, "**", 3);
        nd->as.binary.left  = base;
        nd->as.binary.right = exp;
        return nd;
    }
    return base;
}

/* Level 9: unary -, not, ?, await */
static ASTNode* parse_unary(Parser* p) {
    if (check(p, TOK_AWAIT)) {
        Token* op = advance(p);
        ASTNode* operand = parse_unary(p);
        ASTNode* nd = node_new(ND_AWAIT, op->line, op->col);
        if (!nd) return operand;
        nd->as.await_expr.expr = operand;
        return nd;
    }
    if (check(p, TOK_MINUS)) {
        Token* op = advance(p);
        ASTNode* operand = parse_unary(p);
        ASTNode* nd = node_new(ND_UNARY, op->line, op->col);
        if (!nd) return operand;
        strncpy(nd->as.unary.op, "-", 2);
        nd->as.unary.operand = operand;
        return nd;
    }
    if (check(p, TOK_NOT)) {
        Token* op = advance(p);
        ASTNode* operand = parse_unary(p);
        ASTNode* nd = node_new(ND_UNARY, op->line, op->col);
        if (!nd) return operand;
        strncpy(nd->as.unary.op, "not", 4);
        nd->as.unary.operand = operand;
        return nd;
    }
    if (check(p, TOK_OBSERVE)) {
        Token* op = advance(p);
        ASTNode* operand = parse_unary(p);
        ASTNode* nd = node_new(ND_UNARY, op->line, op->col);
        if (!nd) return operand;
        strncpy(nd->as.unary.op, "?", 2);
        nd->as.unary.operand = operand;
        return nd;
    }
    return parse_postfix(p);
}

/* Level 10: postfix — . () [] */
static ASTNode* parse_postfix(Parser* p) {
    ASTNode* node = parse_primary(p);
    if (!node) return NULL;

    while (!p->had_error) {
        if (check(p, TOK_DOT)) {
            Token* dot = advance(p);
            Token* attr_tok = peek(p, 0);
            /* Accept any identifier-like token as attribute/method name,
             * including keywords used as method names (repeat, count, sort, etc.) */
            if (attr_tok->kind == TOK_EOF || attr_tok->kind == TOK_NEWLINE ||
                attr_tok->kind == TOK_INDENT || attr_tok->kind == TOK_DEDENT ||
                attr_tok->kind == TOK_DOT || attr_tok->kind == TOK_LPAREN ||
                attr_tok->kind == TOK_RPAREN || attr_tok->kind == TOK_LBRACKET ||
                attr_tok->kind == TOK_RBRACKET) {
                parse_error(p, "line %d:%d: expected attribute name after '.'",
                            attr_tok->line, attr_tok->col);
                return node;
            }
            advance(p); /* consume attr name */

            if (check(p, TOK_LPAREN)) {
                /* method call */
                ASTNode* mc = node_new(ND_METHOD_CALL, dot->line, dot->col);
                if (!mc) return node;
                mc->as.method_call.obj = node;
                snprintf(mc->as.method_call.method, 64, "%.63s", attr_tok->text);
                mc->as.method_call.args = parse_call_args(p);
                node = mc;
            } else {
                /* attribute access */
                ASTNode* attr = node_new(ND_ATTRIBUTE, dot->line, dot->col);
                if (!attr) return node;
                attr->as.attribute.obj = node;
                snprintf(attr->as.attribute.attr, 64, "%.63s", attr_tok->text);
                node = attr;
            }
        } else if (check(p, TOK_LPAREN)) {
            /* function call */
            Token* tok = peek(p, 0);
            ASTNode* call = node_new(ND_CALL, tok->line, tok->col);
            if (!call) return node;
            call->as.call.callee = node;
            call->as.call.args   = parse_call_args(p);
            node = call;
        } else if (check(p, TOK_LBRACKET)) {
            Token* tok = advance(p); /* [ */

            /* Look ahead to decide: slice vs. index.
             * A ':' anywhere at depth 0 before ']' means slice. */
            int is_slice = 0;
            {
                int depth = 0, look = 0;
                while (1) {
                    Token* lt = peek(p, look);
                    if (lt->kind == TOK_EOF || lt->kind == TOK_NEWLINE) break;
                    if (lt->kind == TOK_LBRACKET || lt->kind == TOK_LPAREN) depth++;
                    else if (lt->kind == TOK_RBRACKET || lt->kind == TOK_RPAREN) {
                        if (depth == 0) break;
                        depth--;
                    } else if (lt->kind == TOK_COLON && depth == 0) {
                        is_slice = 1; break;
                    }
                    look++;
                }
            }

            if (is_slice) {
                /* slice: [start:stop:step] — any of the three may be omitted */
                ASTNode* start_nd = NULL;
                ASTNode* stop_nd  = NULL;
                ASTNode* step_nd  = NULL;
                /* parse optional start */
                if (!check(p, TOK_COLON)) {
                    start_nd = parse_expr(p);
                    if (p->had_error) { if (start_nd) node_free(start_nd); return node; }
                }
                expect(p, TOK_COLON); /* first ':' */
                if (p->had_error) { if (start_nd) node_free(start_nd); return node; }
                /* parse optional stop */
                if (!check(p, TOK_COLON) && !check(p, TOK_RBRACKET)) {
                    stop_nd = parse_expr(p);
                    if (p->had_error) { if (start_nd) node_free(start_nd); if (stop_nd) node_free(stop_nd); return node; }
                }
                /* optional second ':' + step */
                if (check(p, TOK_COLON)) {
                    advance(p); /* consume second ':' */
                    if (!check(p, TOK_RBRACKET)) {
                        step_nd = parse_expr(p);
                        if (p->had_error) { if (start_nd) node_free(start_nd); if (stop_nd) node_free(stop_nd); if (step_nd) node_free(step_nd); return node; }
                    }
                }
                expect(p, TOK_RBRACKET);
                ASTNode* sl = node_new(ND_SLICE, tok->line, tok->col);
                if (!sl) { if (start_nd) node_free(start_nd); if (stop_nd) node_free(stop_nd); if (step_nd) node_free(step_nd); return node; }
                sl->as.slice.object = node;
                sl->as.slice.start  = start_nd;
                sl->as.slice.stop   = stop_nd;
                sl->as.slice.step   = step_nd;
                node = sl;
            } else {
                ASTNode* idx = parse_expr(p);
                expect(p, TOK_RBRACKET);
                ASTNode* index = node_new(ND_INDEX, tok->line, tok->col);
                if (!index) { node_free(idx); return node; }
                index->as.index_expr.obj   = node;
                index->as.index_expr.index = idx;
                node = index;
            }
        } else if (check(p, TOK_OBSERVE) || check(p, TOK_COLLAPSE) ||
                   check(p, TOK_SPREAD_OP)) {
            /* Postfix Specton operators:
             *   x?    — observe (sample wave)
             *   x~>   — collapse (wave → fixed int)
             *   x<~   — spread  (fixed → wave)
             *
             * '?' is unambiguous (no binary use), always treat as postfix.
             * '~>' and '<~' also have binary forms (a ~> b, a <~ b) parsed
             * at parse_wave_ops.  To disambiguate: treat as postfix UNLESS
             * the next token looks like the start of a sub-expression
             * (IDENT, literal, LPAREN, LBRACKET, LBRACE, prefix - / not).
             * This is a more robust heuristic than listing every possible
             * follower because new operators get postfix-treatment by
             * default — which matches the unary semantics. */
            Token* nx = peek(p, 1);
            int next_is_expr =
                (nx->kind == TOK_IDENT || nx->kind == TOK_INT_LIT ||
                 nx->kind == TOK_FLOAT_LIT || nx->kind == TOK_STR_LIT ||
                 nx->kind == TOK_FSTR_LIT || nx->kind == TOK_WAVE_LIT ||
                 nx->kind == TOK_RANGE_LIT || nx->kind == TOK_TRUE ||
                 nx->kind == TOK_FALSE || nx->kind == TOK_NULL_KW ||
                 nx->kind == TOK_LPAREN || nx->kind == TOK_LBRACKET ||
                 nx->kind == TOK_LBRACE || nx->kind == TOK_NOT ||
                 nx->kind == TOK_SELF);
            int is_postfix = !next_is_expr;
            /* '?' is always postfix regardless. */
            if (peek(p, 0)->kind == TOK_OBSERVE) is_postfix = 1;
            if (!is_postfix) break;
            Token* op = advance(p);
            const char* op_str = (op->kind == TOK_OBSERVE)  ? "?"  :
                                 (op->kind == TOK_COLLAPSE) ? "~>" : "<~";
            ASTNode* nd = node_new(ND_UNARY, op->line, op->col);
            if (!nd) return node;
            strncpy(nd->as.unary.op, op_str, 3);
            nd->as.unary.operand = node;
            node = nd;
        } else {
            break;
        }
    }

    return node;
}

/* parse_call_args: ( arg, arg, ..., name: arg, ... )
 * Keyword arguments (name: expr) are accepted syntactically;
 * the name is discarded and the value is passed positionally.
 * This allows gaussian(center: 0.8, spread: 0.05) style calls.
 * *expr unpacks a list; **expr unpacks a map as positional args. */
static NodeList parse_call_args(Parser* p) {
    NodeList args;
    nodelist_init(&args);
    expect(p, TOK_LPAREN);
    if (p->had_error) return args;

    skip_newlines(p);
    while (!check(p, TOK_RPAREN) && !check(p, TOK_EOF) && !p->had_error) {
        /* Spread: *expr or **expr */
        if (check(p, TOK_STAR) || check(p, TOK_POWER)) {
            int dbl = check(p, TOK_POWER);
            Token* stok = advance(p); /* consume * or ** */
            ASTNode* expr = parse_expr(p);
            ASTNode* spread = node_new(ND_SPREAD_ARG, stok->line, stok->col);
            if (spread) {
                spread->as.spread_arg.expr = expr;
                spread->as.spread_arg.double_star = dbl;
                nodelist_push(&args, spread);
            } else if (expr) {
                node_free(expr);
            }
            skip_newlines(p);
            if (!match(p, TOK_COMMA)) break;
            skip_newlines(p);
            continue;
        }
        /* Keyword arg: IDENT ':' expr — skip the label, parse value */
        if (check(p, TOK_IDENT) && peek(p, 1)->kind == TOK_COLON) {
            advance(p);   /* consume name */
            advance(p);   /* consume ':' */
        }
        ASTNode* arg = parse_expr(p);
        if (arg) nodelist_push(&args, arg);
        skip_newlines(p);
        if (!match(p, TOK_COMMA)) break;
        skip_newlines(p);
    }
    expect(p, TOK_RPAREN);
    return args;
}

/* Array literal: [ expr, expr, ... ] */
static ASTNode* parse_array_literal(Parser* p) {
    Token* tok = expect(p, TOK_LBRACKET);
    if (!tok) return NULL;

    ASTNode* nd = node_new(ND_ARRAY_LIT, tok->line, tok->col);
    if (!nd) return NULL;
    nodelist_init(&nd->as.array_lit.elements);

    skip_newlines(p);
    if (check(p, TOK_RBRACKET)) {
        advance(p);
        return nd;  /* empty list */
    }

    /* Parse first element */
    ASTNode* first = parse_expr(p);
    if (p->had_error || !first) { node_free(nd); return NULL; }

    skip_newlines(p);

    /* Check for list comprehension: [expr for var in iterable [if cond]] */
    if (check(p, TOK_FOR)) {
        node_free(nd); /* discard the array_lit node */
        advance(p);    /* consume 'for' */

        ASTNode* comp = node_new(ND_LIST_COMP, tok->line, tok->col);
        if (!comp) { node_free(first); return NULL; }
        comp->as.list_comp.expr     = first;
        comp->as.list_comp.cond     = NULL;
        comp->as.list_comp.var_name[0] = '\0';

        /* var name */
        Token* vt = peek(p, 0);
        if (vt->kind == TOK_IDENT) {
            snprintf(comp->as.list_comp.var_name, 64, "%.63s", vt->text);
            comp->as.list_comp.var_name[63] = '\0';
            advance(p);
        } else {
            parse_error(p, "line %d: expected variable name after 'for' in list comprehension", vt->line);
            node_free(comp); return NULL;
        }

        /* 'in' */
        Token* in_tok = peek(p, 0);
        if (in_tok->kind != TOK_IN) {
            parse_error(p, "line %d: expected 'in' in list comprehension", in_tok->line);
            node_free(comp); return NULL;
        }
        advance(p); /* consume 'in' */

        /* iterable */
        comp->as.list_comp.iterable = parse_expr(p);
        if (p->had_error || !comp->as.list_comp.iterable) { node_free(comp); return NULL; }

        /* optional 'if cond' */
        skip_newlines(p);
        if (check(p, TOK_IF)) {
            advance(p); /* consume 'if' */
            comp->as.list_comp.cond = parse_expr(p);
            if (p->had_error) { node_free(comp); return NULL; }
        }

        skip_newlines(p);
        if (!expect(p, TOK_RBRACKET)) { node_free(comp); return NULL; }
        return comp;
    }

    /* Normal array literal — first element already parsed */
    nodelist_push(&nd->as.array_lit.elements, first);
    skip_newlines(p);
    while (match(p, TOK_COMMA) && !p->had_error) {
        skip_newlines(p);
        if (check(p, TOK_RBRACKET)) break;
        ASTNode* elem = parse_expr(p);
        if (elem) nodelist_push(&nd->as.array_lit.elements, elem);
        skip_newlines(p);
    }
    expect(p, TOK_RBRACKET);
    return nd;
}

/* Helper: lex and parse a single expression from a C string.
   Returns a heap-allocated ASTNode* or NULL on error. */
static ASTNode* fstr_parse_expr(const char* src) {
    Lexer* lex = lexer_new(src);
    if (!lexer_tokenize(lex)) { lexer_free(lex); return NULL; }
    Parser* sub = parser_new(lex->tokens, lex->tok_count);
    ASTNode* nd = NULL;
    /* Use a throwaway Parser to call the static parse_expr */
    /* We can't call parse_expr directly since it's static, but we
       can call parser_parse and take the first statement's expression */
    ASTNode* prog = parser_parse(sub);
    if (prog && prog->as.program.stmts.count > 0) {
        ASTNode* stmt = prog->as.program.stmts.items[0];
        if (stmt->kind == ND_EXPR_STMT) {
            nd = stmt->as.expr_stmt.expr;
            stmt->as.expr_stmt.expr = NULL; /* detach so node_free doesn't kill it */
        }
    }
    node_free(prog);
    parser_free(sub);
    lexer_free(lex);
    return nd;
}

/* Level 11: primary */
static ASTNode* parse_primary(Parser* p) {
    Token* cur = peek(p, 0);

    switch (cur->kind) {
        case TOK_INT_LIT: {
            ASTNode* nd = node_new(ND_INT_LIT, cur->line, cur->col);
            if (!nd) return NULL;
            nd->as.int_lit.value = cur->data.int_val;
            /* A pure-decimal literal that doesn't fit int64 keeps its digit
             * string so the interpreter can build an exact bignum (instead of
             * the silent saturation strtoll would otherwise give). */
            {
                const char* t = cur->text;
                int decimal = (t[0] != '\0');
                for (const char* q = t; *q; q++) {
                    if (!((*q >= '0' && *q <= '9') || ((q == t) && (*q == '+' || *q == '-')))) {
                        decimal = 0; break;
                    }
                }
                if (decimal) {
                    errno = 0;
                    strtoll(t, NULL, 10);
                    if (errno == ERANGE) nd->as.int_lit.big = strdup(t);
                }
            }
            advance(p);
            return nd;
        }
        case TOK_FLOAT_LIT: {
            ASTNode* nd = node_new(ND_FLOAT_LIT, cur->line, cur->col);
            if (!nd) return NULL;
            nd->as.float_lit.value = cur->data.float_val;
            advance(p);
            return nd;
        }
        case TOK_STR_LIT: {
            ASTNode* nd = node_new(ND_STR_LIT, cur->line, cur->col);
            if (!nd) return NULL;
            const char* src_str = cur->data.c_code ? cur->data.c_code : cur->text;
            nd->as.str_lit.value = (char*)malloc(strlen(src_str) + 1);
            if (nd->as.str_lit.value)
                strcpy(nd->as.str_lit.value, src_str);
            advance(p);
            return nd;
        }
        case TOK_FSTR_LIT: {
            ASTNode* nd = node_new(ND_FSTR_LIT, cur->line, cur->col);
            if (!nd) { advance(p); return NULL; }
            const char* raw = cur->data.c_code ? cur->data.c_code : "";

            /* Count the number of interpolation expressions */
            int n_exprs = 0;
            for (const char* s = raw; *s; s++) {
                if (*s == '{') {
                    if (*(s+1) == '{') { s++; continue; } /* {{ escape */
                    n_exprs++;
                }
            }

            nd->as.fstr_lit.part_count = n_exprs + 1;
            nd->as.fstr_lit.parts = (char**)calloc((size_t)(n_exprs + 1), sizeof(char*));
            nd->as.fstr_lit.expr_count = n_exprs;
            nd->as.fstr_lit.exprs = n_exprs > 0
                ? (ASTNode**)calloc((size_t)n_exprs, sizeof(ASTNode*)) : NULL;

            /* Split raw into alternating literal parts and expressions */
            int pi = 0, ei = 0;
            const char* pos = raw;
            while (pi < n_exprs + 1) {
                /* collect literal up to next un-escaped '{' */
                size_t lit_cap = 64, lit_len = 0;
                char* lit = (char*)malloc(lit_cap);
                const char* scan = pos;
                while (*scan) {
                    if (*scan == '{' && *(scan+1) != '{') break;   /* interpolation start */
                    if (*scan == '{' && *(scan+1) == '{') { /* {{ -> { */
                        if (lit_len + 1 >= lit_cap) { lit_cap *= 2; lit = (char*)realloc(lit, lit_cap); }
                        lit[lit_len++] = '{'; scan += 2; continue;
                    }
                    if (*scan == '}' && *(scan+1) == '}') { /* }} -> } */
                        if (lit_len + 1 >= lit_cap) { lit_cap *= 2; lit = (char*)realloc(lit, lit_cap); }
                        lit[lit_len++] = '}'; scan += 2; continue;
                    }
                    if (lit_len + 1 >= lit_cap) { lit_cap *= 2; lit = (char*)realloc(lit, lit_cap); }
                    lit[lit_len++] = *scan++;
                }
                lit[lit_len] = '\0';
                nd->as.fstr_lit.parts[pi++] = lit;
                pos = scan;

                if (!*pos || pi > n_exprs) break;

                /* pos is at '{': skip it and find matching '}' */
                pos++; /* skip '{' */
                const char* close = pos;
                int depth = 1;
                while (*close && depth > 0) {
                    if (*close == '{') depth++;
                    else if (*close == '}') depth--;
                    if (depth > 0) close++;
                }
                /* [pos .. close) is the expression source */
                size_t elen = (size_t)(close - pos);
                char* expr_src = (char*)malloc(elen + 1);
                memcpy(expr_src, pos, elen);
                expr_src[elen] = '\0';

                nd->as.fstr_lit.exprs[ei++] = fstr_parse_expr(expr_src);
                free(expr_src);

                pos = close; /* points at '}' */
                if (*pos == '}') pos++; /* skip '}' */
            }
            /* fill any remaining parts with empty strings */
            while (pi < n_exprs + 1) {
                nd->as.fstr_lit.parts[pi++] = strdup("");
            }

            advance(p);
            return nd;
        }
        case TOK_TRUE: {
            ASTNode* nd = node_new(ND_BOOL_LIT, cur->line, cur->col);
            if (!nd) return NULL;
            nd->as.bool_lit.value = 1;
            advance(p);
            return nd;
        }
        case TOK_FALSE: {
            ASTNode* nd = node_new(ND_BOOL_LIT, cur->line, cur->col);
            if (!nd) return NULL;
            nd->as.bool_lit.value = 0;
            advance(p);
            return nd;
        }
        case TOK_NULL_KW: {
            ASTNode* nd = node_new(ND_NULL_LIT, cur->line, cur->col);
            advance(p);
            return nd;
        }
        case TOK_WAVE_LIT: {
            ASTNode* nd = node_new(ND_WAVE_LIT, cur->line, cur->col);
            if (!nd) return NULL;
            memcpy(nd->as.wave_lit.weights, cur->data.wave_weights,
                   sizeof(float) * 10);
            advance(p);
            return nd;
        }
        case TOK_RANGE_LIT: {
            ASTNode* nd = node_new(ND_RANGE_LIT, cur->line, cur->col);
            if (!nd) return NULL;
            nd->as.range_lit.lo = cur->data.range.lo;
            nd->as.range_lit.hi = cur->data.range.hi;
            advance(p);
            return nd;
        }
        case TOK_ALLOC: {
            Token* tok = advance(p);
            expect(p, TOK_LPAREN);
            ASTNode* nd = node_new(ND_ALLOC, tok->line, tok->col);
            if (!nd) return NULL;
            nd->as.alloc.type_annot = parse_type(p);
            expect(p, TOK_RPAREN);
            return nd;
        }
        case TOK_LBRACE: {
            /* dict literal: {key: val, key: val, ...}
             * or dict comprehension: {key_expr: val_expr for var in iterable [if cond]} */
            Token* tok = advance(p); /* consume '{' */

            skip_newlines(p);

            /* Empty dict */
            if (check(p, TOK_RBRACE)) {
                advance(p);
                ASTNode* empty = node_new(ND_DICT_LIT, tok->line, tok->col);
                if (!empty) return NULL;
                nodelist_init(&empty->as.dict_lit.keys);
                nodelist_init(&empty->as.dict_lit.values);
                return empty;
            }

            /* Parse first key */
            ASTNode* first_key = parse_expr(p);
            if (p->had_error || !first_key) return NULL;
            if (!expect(p, TOK_COLON)) { node_free(first_key); return NULL; }
            ASTNode* first_val = parse_expr(p);
            if (p->had_error || !first_val) { node_free(first_key); return NULL; }

            skip_newlines(p);

            /* Check for dict comprehension */
            if (check(p, TOK_FOR)) {
                advance(p); /* consume 'for' */

                ASTNode* comp = node_new(ND_DICT_COMP, tok->line, tok->col);
                if (!comp) { node_free(first_key); node_free(first_val); return NULL; }
                comp->as.dict_comp.key_expr  = first_key;
                comp->as.dict_comp.val_expr  = first_val;
                comp->as.dict_comp.cond      = NULL;
                comp->as.dict_comp.var_name[0] = '\0';

                /* var name */
                Token* vt = peek(p, 0);
                if (vt->kind == TOK_IDENT) {
                    snprintf(comp->as.dict_comp.var_name, 64, "%.63s", vt->text);
                    comp->as.dict_comp.var_name[63] = '\0';
                    advance(p);
                } else {
                    parse_error(p, "line %d: expected variable name after 'for' in dict comprehension", vt->line);
                    node_free(comp); return NULL;
                }

                /* 'in' */
                Token* in_tok = peek(p, 0);
                if (in_tok->kind != TOK_IN) {
                    parse_error(p, "line %d: expected 'in' in dict comprehension", in_tok->line);
                    node_free(comp); return NULL;
                }
                advance(p); /* consume 'in' */

                /* iterable */
                comp->as.dict_comp.iterable = parse_expr(p);
                if (p->had_error || !comp->as.dict_comp.iterable) { node_free(comp); return NULL; }

                /* optional 'if cond' */
                skip_newlines(p);
                if (check(p, TOK_IF)) {
                    advance(p); /* consume 'if' */
                    comp->as.dict_comp.cond = parse_expr(p);
                    if (p->had_error) { node_free(comp); return NULL; }
                }

                skip_newlines(p);
                if (!expect(p, TOK_RBRACE)) { node_free(comp); return NULL; }
                return comp;
            }

            /* Normal dict literal — first key:val already parsed */
            ASTNode* nd = node_new(ND_DICT_LIT, tok->line, tok->col);
            if (!nd) { node_free(first_key); node_free(first_val); return NULL; }
            nodelist_init(&nd->as.dict_lit.keys);
            nodelist_init(&nd->as.dict_lit.values);
            nodelist_push(&nd->as.dict_lit.keys,   first_key);
            nodelist_push(&nd->as.dict_lit.values, first_val);

            while (match(p, TOK_COMMA) && !p->had_error) {
                skip_newlines(p);
                if (check(p, TOK_RBRACE)) break;
                ASTNode* key = parse_expr(p);
                if (key) nodelist_push(&nd->as.dict_lit.keys, key);
                expect(p, TOK_COLON);
                ASTNode* val = parse_expr(p);
                if (val) nodelist_push(&nd->as.dict_lit.values, val);
                skip_newlines(p);
            }
            expect(p, TOK_RBRACE);
            return nd;
        }
        case TOK_LBRACKET:
            return parse_array_literal(p);
        case TOK_LPAREN: {
            advance(p); /* ( */
            /* Check for walrus operator: (name := expr) */
            if (peek(p, 0)->kind == TOK_IDENT && peek(p, 1)->kind == TOK_WALRUS) {
                Token* id_tok = peek(p, 0);
                ASTNode* wnd = node_new(ND_WALRUS, id_tok->line, id_tok->col);
                if (!wnd) return NULL;
                snprintf(wnd->as.walrus.name, 64, "%.63s", id_tok->text);
                advance(p); /* consume ident */
                advance(p); /* consume := */
                wnd->as.walrus.value = parse_expr(p);
                if (p->had_error) { node_free(wnd); return NULL; }
                expect(p, TOK_RPAREN);
                return wnd;
            }
            ASTNode* inner = parse_expr(p);
            expect(p, TOK_RPAREN);
            return inner;
        }
        case TOK_SELF: {
            ASTNode* nd = node_new(ND_IDENT, cur->line, cur->col);
            if (!nd) return NULL;
            strncpy(nd->as.ident.name, "self", 63);
            advance(p);
            return nd;
        }
        case TOK_IDENT: {
            /* Check for range expression: ident(..) or just identifier */
            ASTNode* nd = node_new(ND_IDENT, cur->line, cur->col);
            if (!nd) return NULL;
            snprintf(nd->as.ident.name, 64, "%.63s", cur->text);
            advance(p);
            return nd;
        }
        /* Anonymous function: func(params): body  (inline or block) */
        case TOK_FUNC: {
            Token* ftok = advance(p); /* consume 'func' */
            ASTNode* nd = node_new(ND_FUNC_DEF, ftok->line, ftok->col);
            if (!nd) return NULL;
            nd->as.func_def.name[0]   = '\0'; /* anonymous */
            nd->as.func_def.is_method = 0;
            nd->as.func_def.dec_count = 0;
            nd->as.func_def.is_probabilistic = 0;
            memset(&nd->as.func_def.ret_type, 0, sizeof(TypeNode));
            nodelist_init(&nd->as.func_def.body);
            nd->as.func_def.has_vararg = 0;
            nd->as.func_def.vararg_name[0] = '\0';
            nd->as.func_def.params = parse_params_into(p, nd);
            if (p->had_error) { node_free(nd); return NULL; }
            if (match(p, TOK_ARROW))
                nd->as.func_def.ret_type = parse_type(p);
            expect(p, TOK_COLON);
            if (p->had_error) { node_free(nd); return NULL; }
            /* Inline body: if next token is NOT newline/indent, parse single stmt */
            if (!check(p, TOK_NEWLINE) && !check(p, TOK_INDENT)) {
                ASTNode* stmt = parse_stmt(p);
                if (stmt) nodelist_push(&nd->as.func_def.body, stmt);
            } else {
                nd->as.func_def.body = parse_block(p);
            }
            return nd;
        }
        /* Soft-keyword fallbacks: allow these as variable names in expressions */
        case TOK_AGENT:
        case TOK_ON:
        case TOK_REFLECT:
        case TOK_SPAWN:
        case TOK_LOOP:
        case TOK_THINK:
        case TOK_DRIFT:
        case TOK_WHEN:
        case TOK_PIPELINE:
        case TOK_STEP:
        case TOK_TEST_KW:
        case TOK_IS:
        case TOK_VAR_KW:
        case TOK_AT_KW:
        case TOK_EXPECT:
        case TOK_SUPER_KW:
        case TOK_SHOW_KW:
        case TOK_OBJECT_KW:
        case TOK_PREDICT:
        case TOK_SECONDS:
        case TOK_EMIT:
        case TOK_OBSERVE_KW: {
            ASTNode* nd = node_new(ND_IDENT, cur->line, cur->col);
            if (!nd) return NULL;
            snprintf(nd->as.ident.name, 64, "%.63s", cur->text);
            advance(p);
            return nd;
        }
        case TOK_FEDERATED: {
            Token* ftok = advance(p);
            Token* ask_tok = peek(p, 0);
            /* Only a federated expression if followed by ask( */
            if (ask_tok->kind != TOK_IDENT || strcmp(ask_tok->text, "ask") != 0 ||
                peek(p, 1)->kind != TOK_LPAREN) {
                /* treat 'federated' as a plain identifier */
                ASTNode* nd = node_new(ND_IDENT, ftok->line, ftok->col);
                if (!nd) return NULL;
                strncpy(nd->as.ident.name, "federated", 63);
                return nd;
            }
            advance(p);
            ASTNode* nd = node_new(ND_FEDERATED_EXPR, ftok->line, ftok->col);
            if (!nd) return NULL;
            nd->as.federated_expr.question  = NULL;
            nd->as.federated_expr.min_votes = NULL;
            nd->as.federated_expr.timeout   = NULL;
            strncpy(nd->as.federated_expr.key_var, "key", 63);

            expect(p, TOK_LPAREN);
            if (p->had_error) { node_free(nd); return NULL; }

            if (!check(p, TOK_RPAREN))
                nd->as.federated_expr.question = parse_expr(p);

            while (match(p, TOK_COMMA) && !check(p, TOK_RPAREN) && !p->had_error) {
                Token* kw = peek(p, 0);
                if (kw->kind == TOK_IDENT && peek(p, 1)->kind == TOK_ASSIGN) {
                    advance(p); advance(p);
                    ASTNode* val = parse_expr(p);
                    if (strcmp(kw->text, "min_votes") == 0)
                        nd->as.federated_expr.min_votes = val;
                    else if (strcmp(kw->text, "timeout") == 0)
                        nd->as.federated_expr.timeout = val;
                    else node_free(val);
                } else break;
            }

            expect(p, TOK_RPAREN);
            if (p->had_error) { node_free(nd); return NULL; }
            return nd;
        }
        case TOK_LAMBDA: {
            Token* tok = advance(p); /* consume 'lambda' */
            ASTNode* nd = node_new(ND_FUNC_DEF, tok->line, tok->col);
            if (!nd) return NULL;
            nd->as.func_def.name[0] = '\0';  /* anonymous */
            nd->as.func_def.dec_count = 0;
            nd->as.func_def.is_method = 0;
            nd->as.func_def.has_vararg = 0;
            nd->as.func_def.vararg_name[0] = '\0';
            nd->as.func_def.is_probabilistic = 0;
            memset(&nd->as.func_def.ret_type, 0, sizeof(TypeNode));
            nodelist_init(&nd->as.func_def.params);
            nodelist_init(&nd->as.func_def.body);

            /* Parse parameter list (comma-separated idents, no parens needed) */
            while (peek(p, 0)->kind == TOK_IDENT) {
                /* Only consume if next-next is comma or colon */
                if (peek(p, 1)->kind != TOK_COMMA && peek(p, 1)->kind != TOK_COLON)
                    break;
                ASTNode* param = node_new(ND_PARAM, tok->line, tok->col);
                if (!param) { node_free(nd); return NULL; }
                snprintf(param->as.param.name, 64, "%.63s", peek(p, 0)->text);
                param->as.param.name[63] = '\0';
                param->as.param.default_val = NULL;
                param->as.param.has_type = 0;
                nodelist_push(&nd->as.func_def.params, param);
                advance(p); /* consume ident */
                if (!match(p, TOK_COMMA)) break;
            }

            if (!expect(p, TOK_COLON)) { node_free(nd); return NULL; }

            /* Parse body as a single expression, wrapped in ND_RETURN */
            ASTNode* body_expr = parse_expr(p);
            if (!body_expr || p->had_error) { node_free(nd); return NULL; }
            ASTNode* ret = node_new(ND_RETURN, tok->line, tok->col);
            if (!ret) { node_free(nd); node_free(body_expr); return NULL; }
            ret->as.ret.value = body_expr;
            nodelist_push(&nd->as.func_def.body, ret);

            return nd;
        }
        default: {
            parse_error(p, "line %d:%d: unexpected token '%s' in expression",
                        cur->line, cur->col, cur->text);
            return NULL;
        }
    }
}

/* =========================================================
 * parser_parse — entry point
 * ========================================================= */

ASTNode* parser_parse(Parser* p) {
    ASTNode* prog = node_new(ND_PROGRAM, 0, 0);
    if (!prog) return NULL;
    nodelist_init(&prog->as.program.stmts);

    while (!check(p, TOK_EOF)) {
        skip_newlines(p);
        if (check(p, TOK_EOF)) break;

        /* Snapshot position so we can detect no-progress iterations.
         * Without this, certain malformed input (e.g. inline match-case
         * bodies that leave a stray DEDENT the statement parser cannot
         * consume) causes parse_top_level to return NULL repeatedly at
         * the same position — an infinite loop in the parser. */
        int snapshot_pos = p->pos;

        ASTNode* stmt = parse_top_level(p);
        if (stmt) {
            nodelist_push(&prog->as.program.stmts, stmt);
        } else if (p->had_error) {
            /* Sync past the bad statement and continue collecting errors */
            parser_sync(p);
            p->had_error = 0;  /* reset so next iteration can parse */
        }

        /* Forward-progress guard.  If neither parse_top_level nor sync
         * advanced the cursor, we must consume one token ourselves to
         * avoid an infinite loop.  Also flag this as an error so callers
         * know the input was malformed. */
        if (p->pos == snapshot_pos) {
            if (p->error_count == 0) {
                Token* cur = peek(p, 0);
                parse_error(p,
                    "line %d:%d: unexpected token '%s' — parser made no progress",
                    cur->line, cur->col, cur->text);
            }
            advance(p);
            p->had_error = 0;  /* let the loop continue collecting */
        }
    }

    if (p->error_count > 0) {
        /* Restore had_error so callers can check it */
        p->had_error = 1;
        node_free(prog);
        return NULL;
    }
    return prog;
}

/* =========================================================
 * parser_dump — debug AST printer
 * ========================================================= */

static void print_indent(int indent) {
    for (int i = 0; i < indent; i++) printf("  ");
}

static void dump_typnode(TypeNode* t, int indent) {
    print_indent(indent);
    printf("TypeNode: %s%s", t->is_ptr ? "*" : "", t->name);
    if (t->ndims > 0) {
        printf("[");
        for (int i = 0; i < t->ndims; i++) {
            if (i) printf(",");
            printf("%d", t->dims[i]);
        }
        printf("]");
    }
    printf("\n");
}

void parser_dump(ASTNode* node, int indent) {
    if (!node) {
        print_indent(indent);
        printf("(null)\n");
        return;
    }

    print_indent(indent);

    switch (node->kind) {
        case ND_PROGRAM:
            printf("Program [%d stmts]\n", node->as.program.stmts.count);
            for (int i = 0; i < node->as.program.stmts.count; i++)
                parser_dump(node->as.program.stmts.items[i], indent + 1);
            break;

        case ND_IMPORT:
            if (node->as.import.is_from) {
                printf("Import from '%s' names=%d\n", node->as.import.module,
                       node->as.import.name_count);
            } else {
                printf("Import '%s'%s\n", node->as.import.module,
                       node->as.import.alias[0] ? " as ..." : "");
            }
            break;

        case ND_FUNC_DEF:
            printf("FuncDef '%s' params=%d decs=%d method=%d\n",
                   node->as.func_def.name,
                   node->as.func_def.params.count,
                   node->as.func_def.dec_count,
                   node->as.func_def.is_method);
            print_indent(indent + 1);
            printf("RetType: ");
            dump_typnode(&node->as.func_def.ret_type, 0);
            for (int i = 0; i < node->as.func_def.params.count; i++)
                parser_dump(node->as.func_def.params.items[i], indent + 1);
            for (int i = 0; i < node->as.func_def.body.count; i++)
                parser_dump(node->as.func_def.body.items[i], indent + 1);
            break;

        case ND_STRUCT_DEF:
            printf("StructDef '%s' fields=%d methods=%d\n",
                   node->as.struct_def.name,
                   node->as.struct_def.fields.count,
                   node->as.struct_def.methods.count);
            for (int i = 0; i < node->as.struct_def.fields.count; i++)
                parser_dump(node->as.struct_def.fields.items[i], indent + 1);
            for (int i = 0; i < node->as.struct_def.methods.count; i++)
                parser_dump(node->as.struct_def.methods.items[i], indent + 1);
            break;

        case ND_PARAM:
            printf("Param '%s' has_type=%d default=%s\n",
                   node->as.param.name, node->as.param.has_type,
                   node->as.param.default_val ? "yes" : "no");
            if (node->as.param.has_type)
                dump_typnode(&node->as.param.type_annot, indent + 1);
            if (node->as.param.default_val)
                parser_dump(node->as.param.default_val, indent + 1);
            break;

        case ND_FIELD_DEF:
            printf("FieldDef '%s'\n", node->as.field_def.name);
            dump_typnode(&node->as.field_def.type_annot, indent + 1);
            if (node->as.field_def.default_val)
                parser_dump(node->as.field_def.default_val, indent + 1);
            break;

        case ND_ASSIGN:
            printf("Assign has_type=%d\n", node->as.assign.has_type);
            if (node->as.assign.has_type)
                dump_typnode(&node->as.assign.type_annot, indent + 1);
            parser_dump(node->as.assign.target, indent + 1);
            parser_dump(node->as.assign.value,  indent + 1);
            break;

        case ND_AUG_ASSIGN:
            printf("AugAssign op='%s'\n", node->as.aug_assign.op);
            parser_dump(node->as.aug_assign.target, indent + 1);
            parser_dump(node->as.aug_assign.value,  indent + 1);
            break;

        case ND_RETURN:
            printf("Return\n");
            if (node->as.ret.value)
                parser_dump(node->as.ret.value, indent + 1);
            break;

        case ND_RAISE:
            printf("Raise\n");
            if (node->as.raise_stmt.expr)
                parser_dump(node->as.raise_stmt.expr, indent + 1);
            break;

        case ND_IF:
            printf("If elif_count=%d has_else=%d\n",
                   node->as.if_stmt.elif_count, node->as.if_stmt.has_else);
            print_indent(indent + 1); printf("Cond:\n");
            parser_dump(node->as.if_stmt.cond, indent + 2);
            print_indent(indent + 1); printf("Then:\n");
            for (int i = 0; i < node->as.if_stmt.then_body.count; i++)
                parser_dump(node->as.if_stmt.then_body.items[i], indent + 2);
            for (int e = 0; e < node->as.if_stmt.elif_count; e++) {
                print_indent(indent + 1); printf("Elif[%d]:\n", e);
                parser_dump(node->as.if_stmt.elif_conds[e], indent + 2);
                for (int i = 0; i < node->as.if_stmt.elif_bodies[e].count; i++)
                    parser_dump(node->as.if_stmt.elif_bodies[e].items[i], indent + 2);
            }
            if (node->as.if_stmt.has_else) {
                print_indent(indent + 1); printf("Else:\n");
                for (int i = 0; i < node->as.if_stmt.else_body.count; i++)
                    parser_dump(node->as.if_stmt.else_body.items[i], indent + 2);
            }
            break;

        case ND_WAVE_IF:
            printf("WaveIf at_count=%d has_else=%d\n",
                   node->as.wave_if.at_count, node->as.wave_if.has_else);
            print_indent(indent + 1); printf("Subject:\n");
            parser_dump(node->as.wave_if.subject, indent + 2);
            for (int a = 0; a < node->as.wave_if.at_count; a++) {
                print_indent(indent + 1);
                printf("At %d:\n", node->as.wave_if.at_vals[a]);
                for (int i = 0; i < node->as.wave_if.at_bodies[a].count; i++)
                    parser_dump(node->as.wave_if.at_bodies[a].items[i], indent + 2);
            }
            if (node->as.wave_if.has_else) {
                print_indent(indent + 1); printf("Else:\n");
                for (int i = 0; i < node->as.wave_if.else_body.count; i++)
                    parser_dump(node->as.wave_if.else_body.items[i], indent + 2);
            }
            break;

        case ND_FOR:
            printf("For target='%s'\n", node->as.for_stmt.target);
            print_indent(indent + 1); printf("Iterable:\n");
            parser_dump(node->as.for_stmt.iterable, indent + 2);
            print_indent(indent + 1); printf("Body:\n");
            for (int i = 0; i < node->as.for_stmt.body.count; i++)
                parser_dump(node->as.for_stmt.body.items[i], indent + 2);
            break;

        case ND_WAVE_FOR:
            printf("WaveFor state='%s' weight='%s'\n",
                   node->as.wave_for.state_var, node->as.wave_for.weight_var);
            print_indent(indent + 1); printf("Subject:\n");
            parser_dump(node->as.wave_for.subject, indent + 2);
            print_indent(indent + 1); printf("Body:\n");
            for (int i = 0; i < node->as.wave_for.body.count; i++)
                parser_dump(node->as.wave_for.body.items[i], indent + 2);
            break;

        case ND_WHILE:
            printf("While\n");
            print_indent(indent + 1); printf("Cond:\n");
            parser_dump(node->as.while_stmt.cond, indent + 2);
            print_indent(indent + 1); printf("Body:\n");
            for (int i = 0; i < node->as.while_stmt.body.count; i++)
                parser_dump(node->as.while_stmt.body.items[i], indent + 2);
            break;

        case ND_MATCH:
            printf("Match cases=%d\n", node->as.match.cases.count);
            print_indent(indent + 1); printf("Subject:\n");
            parser_dump(node->as.match.subject, indent + 2);
            for (int i = 0; i < node->as.match.cases.count; i++)
                parser_dump(node->as.match.cases.items[i], indent + 1);
            break;

        case ND_MATCH_CASE:
            printf("MatchCase pattern='%s' bindings=%d\n",
                   node->as.match_case.pattern, node->as.match_case.binding_count);
            for (int b = 0; b < node->as.match_case.binding_count; b++) {
                print_indent(indent + 1);
                printf("Bind: %s\n", node->as.match_case.bindings[b]);
            }
            for (int i = 0; i < node->as.match_case.body.count; i++)
                parser_dump(node->as.match_case.body.items[i], indent + 1);
            break;

        case ND_EXPR_STMT:
            printf("ExprStmt\n");
            parser_dump(node->as.expr_stmt.expr, indent + 1);
            break;

        case ND_FREE:
            printf("Free\n");
            parser_dump(node->as.free_stmt.target, indent + 1);
            break;

        case ND_C_INLINE:
            printf("CInline: %s\n",
                   node->as.c_inline.code ? node->as.c_inline.code : "(null)");
            break;

        case ND_BINARY:
            printf("Binary op='%s'\n", node->as.binary.op);
            parser_dump(node->as.binary.left,  indent + 1);
            parser_dump(node->as.binary.right, indent + 1);
            break;

        case ND_UNARY:
            printf("Unary op='%s'\n", node->as.unary.op);
            parser_dump(node->as.unary.operand, indent + 1);
            break;

        case ND_CALL:
            printf("Call args=%d\n", node->as.call.args.count);
            parser_dump(node->as.call.callee, indent + 1);
            for (int i = 0; i < node->as.call.args.count; i++)
                parser_dump(node->as.call.args.items[i], indent + 1);
            break;

        case ND_METHOD_CALL:
            printf("MethodCall method='%s' args=%d\n",
                   node->as.method_call.method, node->as.method_call.args.count);
            parser_dump(node->as.method_call.obj, indent + 1);
            for (int i = 0; i < node->as.method_call.args.count; i++)
                parser_dump(node->as.method_call.args.items[i], indent + 1);
            break;

        case ND_INDEX:
            printf("Index\n");
            parser_dump(node->as.index_expr.obj,   indent + 1);
            parser_dump(node->as.index_expr.index, indent + 1);
            break;

        case ND_ATTRIBUTE:
            printf("Attribute attr='%s'\n", node->as.attribute.attr);
            parser_dump(node->as.attribute.obj, indent + 1);
            break;

        case ND_IDENT:
            printf("Ident '%s'\n", node->as.ident.name);
            break;

        case ND_INT_LIT:
            printf("IntLit %" PRId64 "\n", node->as.int_lit.value);
            break;

        case ND_FLOAT_LIT:
            printf("FloatLit %g\n", node->as.float_lit.value);
            break;

        case ND_STR_LIT:
            printf("StrLit \"%s\"\n",
                   node->as.str_lit.value ? node->as.str_lit.value : "");
            break;

        case ND_BOOL_LIT:
            printf("BoolLit %s\n", node->as.bool_lit.value ? "true" : "false");
            break;

        case ND_NULL_LIT:
            printf("NullLit\n");
            break;

        case ND_WAVE_LIT: {
            printf("WaveLit [");
            for (int i = 0; i < 10; i++) {
                if (i) printf(", ");
                printf("%.3f", node->as.wave_lit.weights[i]);
            }
            printf("]\n");
            break;
        }

        case ND_RANGE_LIT:
            printf("RangeLit %d..%d\n",
                   node->as.range_lit.lo, node->as.range_lit.hi);
            break;

        case ND_ARRAY_LIT:
            printf("ArrayLit elems=%d\n", node->as.array_lit.elements.count);
            for (int i = 0; i < node->as.array_lit.elements.count; i++)
                parser_dump(node->as.array_lit.elements.items[i], indent + 1);
            break;

        case ND_ALLOC:
            printf("Alloc\n");
            dump_typnode(&node->as.alloc.type_annot, indent + 1);
            break;

        case ND_RANGE_EXPR:
            printf("RangeExpr\n");
            if (node->as.range_expr.start)
                parser_dump(node->as.range_expr.start, indent + 1);
            parser_dump(node->as.range_expr.stop,  indent + 1);
            if (node->as.range_expr.step)
                parser_dump(node->as.range_expr.step, indent + 1);
            break;

        default:
            printf("ASTNode(kind=%d) line=%d col=%d\n",
                   (int)node->kind, node->line, node->col);
            break;
    }
}
