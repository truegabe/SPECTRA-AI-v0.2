#ifndef SPECTRA_PARSER_H
#define SPECTRA_PARSER_H
#include "ast.h"

typedef struct {
    Token*  tokens;   /* token array from lexer */
    int     count;    /* total token count */
    int     pos;      /* current position */
    char    error_msg[512];
    int     had_error;
    /* Multi-error collection */
    char    error_msgs[8][256];  /* up to 8 error messages */
    int     error_count;
    int     depth;    /* current recursion depth (parse_expr/parse_stmt) — guards
                       * against a segfault on pathologically nested input */
} Parser;

Parser*   parser_new(Token* tokens, int count);
void      parser_free(Parser* p);
ASTNode*  parser_parse(Parser* p);   /* returns ND_PROGRAM or NULL on error */
void      parser_dump(ASTNode* node, int indent);  /* print AST for debug */

#endif /* SPECTRA_PARSER_H */
