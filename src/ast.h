#ifndef SPECTRA_AST_H
#define SPECTRA_AST_H

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "../runtime/specton.h"
#include "../runtime/tensor.h"

/* =========================================================
 * TokKind — all token types
 * ========================================================= */

typedef enum {
    TOK_INT_LIT=0, TOK_FLOAT_LIT, TOK_STR_LIT,
    TOK_WAVE_LIT,    /* ~{...}~  */
    TOK_RANGE_LIT,   /* |[lo..hi]| */
    /* Keywords */
    TOK_FUNC, TOK_STRUCT, TOK_IF, TOK_ELIF, TOK_ELSE,
    TOK_FOR, TOK_WHILE, TOK_RETURN, TOK_IMPORT, TOK_FROM, TOK_AS,
    TOK_MATCH, TOK_WAVE_IF, TOK_AT_KW, TOK_IN,
    TOK_AND, TOK_OR, TOK_NOT, TOK_TRUE, TOK_FALSE,
    TOK_ALLOC, TOK_FREE, TOK_NULL_KW, TOK_VOID, TOK_SELF,
    /* Type keywords */
    TOK_TY_SPECT, TOK_TY_INT, TOK_TY_FLOAT, TOK_TY_STR_T,
    TOK_TY_BOOL, TOK_TY_BYTE, TOK_TY_DECINT, TOK_TY_WAVFLOAT,
    /* Operators */
    TOK_PLUS, TOK_MINUS, TOK_STAR, TOK_SLASH, TOK_PERCENT,
    TOK_POWER,      /* ** */
    TOK_FLOOR_DIV,  /* // */
    TOK_FSTR_LIT,   /* f"..." f-string literal */
    TOK_TRY,        /* try */
    TOK_EXCEPT,     /* except */
    TOK_BREAK,       /* break */
    TOK_CONTINUE,    /* continue */
    TOK_MATMUL_OP,  /* @ as matrix multiply operator */
    TOK_COLLAPSE,   /* ~> */
    TOK_SPREAD_OP,  /* <~ */
    TOK_INTERFERE,  /* >< */
    TOK_RESONATE,   /* <> */
    TOK_OBSERVE,    /* ?  */
    TOK_FUZZY_EQ,   /* ~= */
    TOK_EQ, TOK_NEQ, TOK_LT, TOK_GT, TOK_LTE, TOK_GTE,
    TOK_WALRUS,          /* := */
    TOK_ASSIGN,          /* =  */
    TOK_PLUS_ASSIGN,     /* += */
    TOK_MINUS_ASSIGN,    /* -= */
    TOK_STAR_ASSIGN,     /* *= */
    TOK_ARROW,           /* -> */
    TOK_DOTDOT,          /* .. */
    /* Delimiters */
    TOK_LPAREN, TOK_RPAREN,
    TOK_LBRACKET, TOK_RBRACKET,
    TOK_LBRACE, TOK_RBRACE,
    TOK_COMMA, TOK_DOT, TOK_COLON, TOK_SEMICOLON,
    /* Special */
    TOK_DECORATOR,       /* @name — data.dec_name holds the name */
    TOK_C_INLINE_START,  /* @c_inline: + C block — data.c_code holds it */
    TOK_NEWLINE,
    TOK_INDENT,
    TOK_DEDENT,
    TOK_EOF,
    TOK_IDENT,
    TOK_AGENT,        /* agent     */
    TOK_ON,           /* on        */
    TOK_REFLECT,      /* reflect   */
    TOK_FEDERATED,    /* federated */
    TOK_LISTEN,       /* listen    */
    TOK_PIPE,         /* |>        */
    TOK_SPAWN,        /* spawn     */
    TOK_LOOP,         /* loop      */
    TOK_REPEAT,       /* repeat    */
    TOK_IS,           /* is        */
    TOK_THINK,        /* think     */
    TOK_EMIT,         /* emit      */
    TOK_DRIFT,        /* drift     */
    TOK_WHEN,         /* when      */
    TOK_PIPELINE,     /* pipeline  */
    TOK_STEP,         /* step      */
    TOK_TEST_KW,      /* test      */
    TOK_EXPECT,       /* expect    */
    TOK_OBJECT_KW,    /* object    */
    TOK_SHOW_KW,      /* show      */
    TOK_RAISE,        /* raise     */
    TOK_REQUIRES,     /* requires  */
    TOK_YIELD,        /* yield     */
    TOK_ENUM,         /* enum      */
    TOK_LAMBDA,       /* lambda    */
    TOK_PREDICT,      /* predict   */
    TOK_SECONDS,      /* seconds   */
    TOK_VAR_KW,       /* var       */
    TOK_SUPER_KW,     /* super     */
    TOK_PROBABILISTIC, /* probabilistic */
    TOK_OBSERVE_KW,   /* observe (block keyword) */
    TOK_WITH,         /* with */
    TOK_ASYNC,        /* async */
    TOK_AWAIT,        /* await */
    TOK_COUNT
} TokKind;

/* =========================================================
 * Token struct
 * ========================================================= */

typedef struct {
    TokKind kind;
    char    text[256];
    int     line, col;
    union {
        int64_t  int_val;
        double   float_val;
        float    wave_weights[10];
        struct { int lo; int hi; } range;
        char     dec_name[64];
        char*    c_code;           /* heap-allocated for TOK_C_INLINE_START */
    } data;
} Token;

/* =========================================================
 * NodeList — dynamic array of ASTNode*
 * ========================================================= */

typedef struct {
    struct ASTNode** items;
    int count;
    int cap;
} NodeList;

void nodelist_init(NodeList* nl);
void nodelist_push(NodeList* nl, struct ASTNode* node);
void nodelist_free(NodeList* nl);   /* frees the items array but NOT the nodes */

/* =========================================================
 * TypeNode
 * ========================================================= */

typedef struct {
    char name[64];
    int  dims[8];
    int  ndims;
    int  is_ptr;
} TypeNode;

/* =========================================================
 * NodeKind enum
 * ========================================================= */

typedef enum {
    ND_PROGRAM=0, ND_IMPORT,
    ND_FUNC_DEF, ND_STRUCT_DEF, ND_PARAM, ND_FIELD_DEF,
    ND_ASSIGN, ND_AUG_ASSIGN, ND_RETURN,
    ND_IF, ND_WAVE_IF, ND_FOR, ND_WAVE_FOR, ND_WHILE, ND_TRY,
    ND_BREAK, ND_CONTINUE,
    ND_MATCH, ND_MATCH_CASE,
    ND_EXPR_STMT, ND_FREE, ND_C_INLINE,
    ND_BINARY, ND_UNARY, ND_CALL, ND_METHOD_CALL,
    ND_INDEX, ND_ATTRIBUTE, ND_IDENT,
    ND_INT_LIT, ND_FLOAT_LIT, ND_STR_LIT, ND_BOOL_LIT, ND_NULL_LIT,
    ND_WAVE_LIT, ND_RANGE_LIT, ND_ARRAY_LIT, ND_DICT_LIT, ND_FSTR_LIT,
    ND_ALLOC, ND_RANGE_EXPR,
    ND_AGENT_DEF,      /* agent "name": on event: ... */
    ND_ON_HANDLER,     /* on start: / on message(var): */
    ND_REFLECT_STMT,   /* reflect <expr> */
    ND_FEDERATED_EXPR, /* federated ask("q", min_votes=N) */
    ND_SPAWN_STMT,     /* spawn [name]: body */
    ND_DESTRUCT_ASSIGN, /* a, b = expr */
    ND_LOOP_STMT,       /* loop: body */
    ND_REPEAT_STMT,     /* repeat n: body */
    ND_THINK_STMT,      /* think [name]: body */
    ND_EMIT_STMT,       /* emit expr */
    ND_DRIFT_DEF,       /* drift name = expr */
    ND_WHEN_STMT,       /* when cond: body */
    ND_PIPELINE_DEF,    /* pipeline name: step ... */
    ND_TEST_BLOCK,      /* test "desc": body */
    ND_EXPECT_STMT,     /* expect expr */
    ND_ON_CHANGE,       /* on change var: body */
    ND_OBJECT_DEF,      /* object Name: dim ... predict ... */
    ND_SHOW_STMT,       /* show ObjectName [as "alias"] */
    ND_RAISE,           /* raise <expr> — user exception */
    ND_REQUIRES,        /* requires cap1, cap2 — capability declaration */
    ND_LIST_COMP,       /* [expr for var in iterable [if cond]] */
    ND_DICT_COMP,       /* {k: v for var in iterable [if cond]} */
    ND_YIELD,           /* yield <expr> */
    ND_ENUM_DEF,        /* enum Name: VAL1 \n VAL2 ... */
    ND_WALRUS,          /* name := expr */
    ND_PREDICT_LOOP,    /* predict duration step body */
    ND_SLICE,           /* expr[start:stop:step] */
    ND_SPREAD_ARG,      /* *expr or **expr in call arg list */
    ND_OBSERVE_BLOCK,   /* observe: body */
    ND_WITH,            /* with expr [as name]: body */
    ND_AWAIT,           /* await <expr> */
    ND_COUNT
} NodeKind;

/* =========================================================
 * ObjectDimSpec — one dimension in an object block
 * ========================================================= */

typedef struct {
    char group[32];      /* "kinematic", "state", "intent", etc. */
    char var_name[64];   /* variable name */
    struct ASTNode* init_expr;  /* initializer expression */
} ObjectDimSpec;

/* =========================================================
 * ASTNode struct — complete tagged union
 * ========================================================= */

typedef struct ASTNode {
    NodeKind kind;
    int line, col;
    union {

        struct { NodeList stmts; } program;

        struct {
            char module[128]; char alias[64];
            char names[8][64]; int name_count; int is_from;
        } import;

        struct {
            char name[64];
            NodeList params;
            TypeNode ret_type;
            NodeList body;
            char decorators[8][32]; int dec_count;
            int is_method;
            int has_vararg;          /* does this func have *args? */
            char vararg_name[64];    /* name of the *args param */
            int is_probabilistic;    /* probabilistic func modifier */
            int is_async;            /* async func modifier */
        } func_def;

        struct {
            char name[64];
            char parent_name[64];   /* "" if no parent; set by `struct Child(Parent):` */
            NodeList fields;
            NodeList methods;
        } struct_def;

        struct {
            char name[64];
            TypeNode type_annot; int has_type;
            struct ASTNode* default_val;
        } param;

        struct {
            char name[64];
            TypeNode type_annot;
            struct ASTNode* default_val;
        } field_def;

        struct {
            struct ASTNode* target;
            struct ASTNode* value;
            TypeNode type_annot; int has_type;
        } assign;

        struct {
            struct ASTNode* target;
            struct ASTNode* value;
            char op[4];
        } aug_assign;

        struct { struct ASTNode* value; } ret;

        struct {
            struct ASTNode* cond;
            NodeList then_body;
            struct ASTNode* elif_conds[64];
            NodeList elif_bodies[64];
            int elif_count;
            NodeList else_body; int has_else;
        } if_stmt;

        struct {
            struct ASTNode* subject;
            int at_vals[16];
            NodeList at_bodies[16]; int at_count;
            NodeList else_body; int has_else;
        } wave_if;

        struct {
            char target[64];
            struct ASTNode* iterable;
            NodeList body;
            int  is_async;   /* `async for x in channel:` — consume until closed */
        } for_stmt;

        struct {
            char state_var[64]; char weight_var[64];
            struct ASTNode* subject;
            NodeList body;
        } wave_for;

        struct { struct ASTNode* cond; NodeList body; } while_stmt;

        struct {
            NodeList try_body;
            char     exc_var[64];  /* "" if no binding */
            NodeList handler;
            int      has_except;
        } try_stmt;

        struct { struct ASTNode* subject; NodeList cases; } match;

        struct {
            char pattern[48];   /* widened from 16: large int ranges need up to ~22 chars */
            char bindings[4][64]; int binding_count;
            NodeList body;
        } match_case;

        struct { struct ASTNode* expr; } expr_stmt;
        struct { struct ASTNode* target; } free_stmt;
        struct { char* code; } c_inline;

        struct { struct ASTNode* left; struct ASTNode* right; char op[4]; } binary;
        struct { struct ASTNode* operand; char op[4]; } unary;

        struct { struct ASTNode* callee; NodeList args; } call;

        struct {
            struct ASTNode* obj;
            char method[64];
            NodeList args;
        } method_call;

        struct { struct ASTNode* obj; struct ASTNode* index; } index_expr;
        struct { struct ASTNode* obj; char attr[64]; } attribute;
        struct { char name[64]; } ident;
        struct { int64_t value; char* big; } int_lit;   /* big != NULL: decimal literal too large for int64 (heap) */
        struct { double value; } float_lit;
        struct { char* value; } str_lit;   /* heap-allocated */
        struct { int value; } bool_lit;
        struct { float weights[10]; } wave_lit;
        struct { int lo; int hi; } range_lit;
        struct { NodeList elements; } array_lit;
        struct { NodeList keys; NodeList values; } dict_lit;
        struct {
            char**           parts;       /* string segments between {} */
            int              part_count;
            struct ASTNode** exprs;       /* expressions inside {} */
            int              expr_count;
        } fstr_lit;
        struct { TypeNode type_annot; } alloc;
        struct {
            struct ASTNode* start;  /* NULL if range(n) */
            struct ASTNode* stop;
            struct ASTNode* step;   /* NULL if no step */
        } range_expr;

        struct {
            char     name[128];
            NodeList handlers;  /* list of ND_ON_HANDLER nodes */
        } agent_def;

        struct {
            char     event[32];  /* "start", "message", "tick" */
            char     param[64];  /* msg var name for on message(var) */
            int      has_param;
            NodeList body;
        } on_handler;

        struct { struct ASTNode* expr; } reflect_stmt;

        struct {
            char name[128];
            NodeList body;
        } spawn_stmt;

        struct {
            char targets[8][64];
            int  target_count;
            struct ASTNode* value;
        } destruct_assign;

        struct { NodeList body; } loop_stmt;

        struct {
            struct ASTNode* count_expr;
            NodeList body;
        } repeat_stmt;

        struct {
            char name[128];
            NodeList body;
        } think_stmt;

        struct { struct ASTNode* expr; } emit_stmt;

        struct {
            char name[64];
            struct ASTNode* init_val;
        } drift_def;

        struct {
            struct ASTNode* cond;
            NodeList body;
        } when_stmt;

        struct {
            char name[64];
            char step_names[16][64];
            struct ASTNode* step_funcs[16];
            int  step_count;
        } pipeline_def;

        struct {
            char desc[256];
            NodeList body;
        } test_block;

        struct { struct ASTNode* expr; } expect_stmt;

        struct {
            char     var_name[64];
            NodeList body;
        } on_change;

        struct {
            struct ASTNode* question;  /* string expr */
            struct ASTNode* min_votes; /* int expr, NULL = default 1 */
            struct ASTNode* timeout;   /* int expr, NULL = default 60 */
            char            key_var[64]; /* agent key variable, default "key" */
        } federated_expr;

        struct {
            char name[64];
            ObjectDimSpec dims[64];
            int dim_count;
            struct ASTNode* predict_duration;
            struct ASTNode* predict_step;
            NodeList predict_body;
        } object_def;

        struct {
            char object_name[64]; /* object-based show (legacy): name of object */
            char alias[128];      /* object-based show: alias for display */
            NodeList exprs;       /* expression-list show: values to display */
            char label[64];       /* expression-list show: optional "as" label */
        } show_stmt;

        struct { struct ASTNode* expr; } raise_stmt;
        struct {
            char  caps[16][32];
            int   cap_count;
        } requires_stmt;

        struct {
            struct ASTNode* expr;         /* the mapped expression */
            char            var_name[64]; /* loop variable name */
            struct ASTNode* iterable;     /* what to iterate */
            struct ASTNode* cond;         /* optional filter (NULL = no filter) */
        } list_comp;

        struct {
            struct ASTNode* key_expr;     /* key expression */
            struct ASTNode* val_expr;     /* value expression */
            char            var_name[64]; /* loop variable name */
            struct ASTNode* iterable;
            struct ASTNode* cond;         /* NULL if no filter */
        } dict_comp;

        struct { struct ASTNode* value; } yield_stmt;

        struct {
            char name[64];
            char variants[32][64];
            int  variant_count;
            /* payload support: per-variant field names (up to 4 each) */
            char fields[32][4][32];  /* fields[variant_idx][field_idx] */
            int  field_counts[32];   /* number of fields for each variant */
        } enum_def;

        struct { char name[64]; struct ASTNode* value; } walrus;

        struct {
            struct ASTNode* duration;   /* total simulation time */
            struct ASTNode* step_size;  /* dt per iteration */
            NodeList body;
        } predict_loop;

        struct {
            struct ASTNode* object;
            struct ASTNode* start;   /* NULL = 0 */
            struct ASTNode* stop;    /* NULL = len */
            struct ASTNode* step;    /* NULL = 1 */
        } slice;

        struct {
            struct ASTNode* expr;   /* the argument expression */
            int double_star;        /* 0 = *, 1 = ** */
        } spread_arg;

        struct {
            NodeList body;
        } observe_block;

        struct {
            struct ASTNode* expr;   /* the context expression */
            char  alias[64];        /* "as name" variable (empty if no "as") */
            NodeList body;
        } with_stmt;

        struct { struct ASTNode* expr; } await_expr;

    } as;
} ASTNode;

/* =========================================================
 * Function declarations
 * ========================================================= */

ASTNode*    node_new(NodeKind kind, int line, int col);
void        node_free(ASTNode* n);   /* recursively frees children */
const char* node_kind_name(NodeKind k);
const char* tok_kind_name(TokKind k);

#endif /* SPECTRA_AST_H */
