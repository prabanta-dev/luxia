/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright (C) 2026 Maurizio Cammalleri */
/*
 * test_luxia.c - the Luxia front end against expected results. Each case
 * is a source, what it must give (the tokens in the short form of
 * limba_lx_show, or the syntax tree on one line) and the diagnoses it
 * must give as code@line:column, notes as L0000.
 */
#include "front/diag.h"
#include "front/source.h"
#include "front/gen.h"
#include "front/lex.h"
#include "front/parse.h"
#include "eval/eval.h"
#include "limba/limba_luxia.h"
#include "limba/math.h"
#include "limba/opt.h"
#include "opt/pass.h"
#include "front/lower.h"
#include "front/sema.h"
#include "common/xalloc.h"

#include <dirent.h>
#include <errno.h>
#include <stdarg.h>
#include <spawn.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

typedef struct {
    const char *src;
    const char *tokens;
    const char *errors;
} lex_case;

static const lex_case lex_cases[] = {
    {"", "eof", ""},
    {"program Hello; begin end.", "program id:hello ; begin end . eof", ""},
    /* names fold to lowercase; keywords are lowercase only */
    {"Conto conto CONTO", "id:conto id:conto id:conto eof", ""},
    {"BEGIN Begin", "begin begin eof", "L0006@1:1 L0006@1:7"},
    {"beginning ends", "id:beginning id:ends eof", ""},
    {"_x", "id:x eof", "L0002@1:1"},
    /* integers */
    {"0 123 1_000_000 0xFF 0xff 0o17 0b1010",
     "int:0 int:123 int:1000000 int:255 int:255 int:15 int:10 eof", ""},
    {"18446744073709551615 18446744073709551616",
     "int:18446744073709551615 int:big eof", ""},
    {"1__0 12abc 0XFF 1E5", "int:0 int:0 int:0 real:0 eof",
     "L0007@1:1 L0007@1:6 L0007@1:12 L0007@1:18"},
    {"_1 1_ 0x 1e", "int:1 int:0 int:0 real:0 eof",
     "L0002@1:1 L0007@1:4 L0007@1:7 L0007@1:10"},
    {"0b102", "int:0 eof", "L0007@1:1"},
    /* reals, and 1..10 is a range */
    {"1.0 2.5e3 2e10 0.5 6.25e-2 1e+2",
     "real:1 real:2500 real:20000000000 real:0.5 real:0.0625 real:100 eof", ""},
    {"1e400", "real:inf eof", ""}, /* exact, no error until typed */
    {"1..10 a[1..n]", "int:1 .. int:10 id:a [ int:1 .. id:n ] eof", ""},
    /* operators and punctuation */
    {"+ - * / ** & = <> < <= > >= := : ; , . .. ( ) [ ] ^",
     "+ - * / ** & = <> < <= > >= := : ; , . .. ( ) [ ] ^ eof", ""},
    {"x:=1 a.b p^.x", "id:x := int:1 id:a . id:b id:p ^ . id:x eof", ""},
    /* => for an argument by name; = > apart is two tokens */
    {"f(x => 1) a = > b", "id:f ( id:x => int:1 ) id:a = > id:b eof", ""},
    /* comments */
    {"a // x\nb (* c (* d *) e *) f", "id:a id:b id:f eof", ""},
    {"a (* b (* c *)", "id:a eof", "L0004@1:3"},
    /* strings and characters, as in Ada */
    {"\"ciao\" \"dice \"\"ciao\"\"\" \"\"",
     "str:\"ciao\" str:\"dice \"\"ciao\"\"\" str:\"\" eof", ""},
    {"x := \"abc\ny", "id:x := str:\"abc\" id:y eof", "L0003@1:6"},
    {"\"a\tb\"", "str:\"ab\" eof", "L0009@1:3"},
    {"'a' ''' '\xc3\xa8'", "char:U+0061 char:U+0027 char:U+00E8 eof", ""},
    /* 'ab' is one error, up to the apostrophe that closes it */
    {"'' 'ab'", "char:U+0000 char:U+0061 eof", "L0005@1:1 L0005@1:4"},
    /* characters that start no token; columns count UTF-8 characters */
    {"a @ b ~", "id:a id:b eof", "L0002@1:3 L0002@1:7"},
    /* the braces of an aggregate (§ 6.8) */
    {"{a: 1; b}", "{ id:a : int:1 ; id:b } eof", ""},
    {"\"\xc3\xa8\" @", "str:\"\xc3\xa8\" eof", "L0002@1:5"},
    {"x \xc3\xa8", "id:x eof", "L0002@1:3"},
    {"a\n  @", "id:a eof", "L0002@2:3"},
    /* encoding */
    {"a \xff b", "eof", "L0001@1:3"},
    {"a \xed\xa0\x80", "eof", "L0001@1:3"},
    {"\xef\xbb\xbf"
     "begin",
     "begin eof", ""},
};

/* the tokens and the diagnoses of src, in the forms of the cases; with
   printed, the printed report instead of the tokens */
static void lex_string(const char *src, char **tokens, char **errors,
                       bool printed)
{
    limba_source s;
    limba_source_init(&s);
    uint32_t f = limba_source_add(&s, "t.luxia", src, strlen(src));
    limba_report rep;
    limba_report_init(&rep, &s, 'L', 0);
    limba_lx lx;
    limba_lx_init(&lx);
    limba_lx_run(&lx, &s, f, &rep);

    size_t n;
    FILE *out = open_memstream(tokens, &n);
    for (uint32_t i = 0; i < lx.ntok; i++) {
        if (i)
            fputc(' ', out);
        limba_lx_show(out, &lx, &lx.tok[i]);
    }
    fclose(out);
    out = open_memstream(errors, &n);
    for (uint32_t i = 0; i < rep.count; i++) {
        limba_where w;
        if (!limba_source_where(&s, rep.item[i].loc, &w))
            w.line = w.col = 0;
        fprintf(out, "%sL%04u@%u:%u", i ? " " : "", rep.item[i].code, w.line,
                w.col);
    }
    fclose(out);
    if (printed) {
        free(*tokens);
        out = open_memstream(tokens, &n);
        limba_report_print(&rep, out);
        fclose(out);
    }
    limba_lx_free(&lx);
    limba_report_free(&rep);
    limba_source_free(&s);
}

static int test_lexer(void)
{
    int failures = 0;
    size_t count = sizeof(lex_cases) / sizeof(lex_cases[0]);
    for (size_t i = 0; i < count; i++) {
        const lex_case *c = &lex_cases[i];
        char *tokens, *errors;
        lex_string(c->src, &tokens, &errors, false);
        if (strcmp(tokens, c->tokens) || strcmp(errors, c->errors)) {
            fprintf(stderr,
                    "test_luxia: lexer case %zu\n  tokens   %s\n  expected "
                    "%s\n  errors   %s\n  expected %s\n",
                    i, tokens, c->tokens, errors, c->errors);
            failures++;
        }
        free(tokens);
        free(errors);
    }
    return failures;
}

/* the printed form of a diagnosis, with its line of source */
static int test_report(void)
{
    static const char want[] =
        "t.luxia:1:6: error[L0003]: string not closed on its line\n"
        " 1 | x := \"abc\n"
        "   |      ^~~~\n";
    char *text, *errors;
    lex_string("x := \"abc", &text, &errors, true);
    int failures = 0;
    if (strcmp(text, want)) {
        fprintf(stderr, "test_luxia: printed report\n%s\nexpected\n%s", text,
                want);
        failures++;
    }
    free(text);
    free(errors);
    return failures;
}

/* the error limit stops the report and says so */
static int test_limit(void)
{
    limba_source s;
    limba_source_init(&s);
    const char *src = "@ @ @ @ @ @ @ @ @ @";
    uint32_t f = limba_source_add(&s, "t.luxia", src, strlen(src));
    limba_report rep;
    limba_report_init(&rep, &s, 'L', 4);
    limba_lx lx;
    limba_lx_init(&lx);
    limba_lx_run(&lx, &s, f, &rep);
    int failures = 0;
    if (rep.errors != 4 || !rep.full) {
        fprintf(stderr, "test_luxia: limit 4, got %u errors, full %d\n",
                rep.errors, rep.full);
        failures++;
    }
    limba_lx_free(&lx);
    limba_report_free(&rep);
    limba_source_free(&s);
    return failures;
}

/* the parser: a tree on one line and the diagnoses */
typedef struct {
    const char *src;
    const char *tree;
    const char *errors;
} parse_case;

static const parse_case expr_cases[] = {
    /* the five levels */
    {"a + b * c", "(binary + a (binary * b c))", ""},
    {"a * b + c", "(binary + (binary * a b) c)", ""},
    {"a - b - c", "(binary - (binary - a b) c)", ""},
    {"a & b & c", "(binary & (binary & a b) c)", ""},
    {"a div b mod c", "(binary mod (binary div a b) c)", ""},
    {"a shl 2 + 1", "(binary + (binary shl a 2) 1)", ""},
    {"-2 ** 2", "(unary - (binary ** 2 2))", ""},
    {"-a * b", "(unary - (binary * a b))", ""},
    {"-a + b", "(binary + (unary - a) b)", ""},
    {"a = -b", "(binary = a (unary - b))", ""},
    {"not a = b", "(binary = (unary not a) b)", ""},
    {"-not a", "(unary - (unary not a))", ""},
    {"a = b and c < d", "(binary and (binary = a b) (binary < c d))", ""},
    {"a and b and c", "(binary and (binary and a b) c)", ""},
    {"(a or b) and c", "(binary and (binary or a b) c)", ""},
    {"x in 1..10", "(in x 1 10)", ""},
    {"x in T and y", "(binary and (in x t -) y)", ""},
    /* operands */
    {"f(x, y:3, z:0:9)", "(call f [x (fmt y 3 -) (fmt z 0 9)])", ""},
    {"a.b[i]^.c", "(sel (deref (index (sel a b) i)) c)", ""},
    {"p()", "(call p [])", ""},
    {"new(Node)", "(new (tname node - -))", ""},
    {"Float64(i) / 2.5", "(binary / (call float64 [i]) 2.5)", ""},
    {"'a' & \"b\" & nil = true",
     "(binary = (binary & (binary & 'a' \"b\") nil) true)", ""},
    /* the rules of rigour */
    {"a and b or c", "(binary or (binary and a b) c)", "L0011@1:9"},
    {"a < b < c", "(binary < (binary < a b) c)", "L0012@1:7"},
    {"a = b <> c", "(binary <> (binary = a b) c)", "L0012@1:7"},
    {"a ** b ** c", "(binary ** (binary ** a b) c)", "L0012@1:8"},
    {"a * -b", "(binary * a (unary - b))", "L0013@1:5"},
    {"a + -b", "(binary + a (unary - b))", "L0013@1:5"},
    {"2 ** -1", "(binary ** 2 (unary - 1))", "L0013@1:6"},
    {"not -a", "(unary not (unary - a))", "L0013@1:5"},
    {"not a ** b", "(binary ** (unary not a) b)", "L0014@1:7"},
    {"abs x ** 2", "(binary ** (unary abs x) 2)", "L0014@1:7"},
    {"a = = b", "(binary = (binary = a error) b)", "L0010@1:5"},
    {"(a", "a", "L0010@1:3"},
};

static const parse_case program_cases[] = {
    {"program p; begin end.", "(program p [] [])", ""},
    {"program p;\n"
     "const N = 10;\n"
     "var s: Int32 := 0;\n"
     "begin\n"
     "  for var i := 1 to N do\n"
     "    s := s + i;\n"
     "  end;\n"
     "end p.",
     "(program p [(const n - 10) (var [s] (tname int32 - -) 0)] [(for to i "
     "- (range 1 n) [(assign s (binary + s i))])])",
     ""},
    {"program p;\n"
     "function f(a, b: Int32; var c: Int32): Int32;\n"
     "begin\n"
     "  case a of\n"
     "    when 1, 2..3: return b;\n"
     "    else return c;\n"
     "  end;\n"
     "end f;\n"
     "begin\n"
     "  loop\n"
     "    exit when x > 0;\n"
     "  end;\n"
     "  while x < 1 do x := x + 1; end;\n"
     "  repeat x := 1; until x = 1;\n"
     "  for var i: Int32 := 10 downto 1 do continue; end;\n"
     "end.",
     "(program p [(routine function f [(param [a b] (tname int32 - -)) "
     "(param var [c] (tname int32 - -))] (tname int32 - -) (body [] [(case "
     "a [(when [(label 1 -) (label 2 3)] [(return b)])] [(return c)])]))] "
     "[(loop [(exit (binary > x 0))]) (while (binary < x 1) [(assign x "
     "(binary + x 1))]) (repeat [(assign x 1)] (binary = x 1)) (for downto "
     "i (tname int32 - -) (range 10 1) [(continue -)])])",
     ""},
    {"program p;\n"
     "type\n"
     "  Colore = (Rosso, Verde);\n"
     "  P = ^Nodo;\n"
     "  Nodo = record\n"
     "    x, y: Float64;\n"
     "    next: P;\n"
     "  end;\n"
     "  V = array[Int32 range 1..10] of Float64;\n"
     "  M = new Float64;\n"
     "procedure q(out r: array[Int32 range <>] of Byte);\n"
     "begin\n"
     "end;\n"
     "begin\n"
     "end.",
     "(program p [(type colore (tenum [rosso verde])) (type p (tptr (tname "
     "nodo - -))) (type nodo (trecord [(field [x y] (tname float64 - -)) "
     "(field [next] (tname p - -))])) (type v (tarray (tname int32 1 10) "
     "(tname float64 - -))) (type m (tnew (tname float64 - -))) (routine "
     "procedure q [(param out [r] (topen (tbox int32) (tname byte - -)))] - (body [] "
     "[]))] [])",
     ""},
    {"program p;\n"
     "begin\n"
     "  if a then\n"
     "    f();\n"
     "  elsif b then\n"
     "    var x := 1;\n"
     "  else\n"
     "    g(1);\n"
     "  end;\n"
     "end.",
     "(program p [] [(if [(arm a [(callst (call f []))]) (arm b [(var [x] - "
     "1)])] [(callst (call g [1]))])])",
     ""},
    /* errors, and the parser going on after them */
    {"program p;\nbegin\n  x := 1\n  y := 2;\nend.",
     "(program p [] [(assign x 1) (assign y 2)])", "L0010@3:9"},
    {"program p; begin x := 1;; end.", "(program p [] [(assign x 1)])",
     "L0018@1:25"},
    {"program p; begin x = 1; end.", "(program p [] [error])", "L0016@1:20"},
    {"program p; begin f; end.", "(program p [] [error])", "L0016@1:19"},
    {"program p; begin x := a and b or c; end.",
     "(program p [] [(assign x (binary or (binary and a b) c))])",
     "L0011@1:31"},
    {"program p; begin for i := 1 to 2 do end; end.",
     "(program p [] [(for to i - (range 1 2) [])])", "L0010@1:22"},
    {"program p; procedure a; begin end; begin end.",
     "(program p [(routine procedure a [] - (body [] []))] [])", "L0010@1:23"},
    {"program p; procedure a(); begin end b; begin end.",
     "(program p [(routine procedure a [] - (body [] []))] [])", "L0015@1:37"},
    /* a routine inside another: the grammar takes it, the semantic phase
       allows one level (§ 8.9) */
    {"program p;\n"
     "procedure a();\n"
     "  procedure b();\n"
     "  begin\n"
     "  end;\n"
     "begin\n"
     "end;\n"
     "begin\n"
     "end.",
     "(program p [(routine procedure a [] - (body [(routine procedure b [] "
     "- (body [] []))] []))] [])",
     ""},
    {"program p;\nbegin\n  if a then\n    x := 1;\n   end;\nend.",
     "(program p [] [(if [(arm a [(assign x 1)])] -)])", "L0020@5:4"},
    {"program p; begin end. x", "(program p [] [])", "L0019@1:23"},
    {"program p; begin if a then begin x := 1; end; end.",
     "(program p [] [(if [(arm a [(assign x 1)])] -)])",
     "L0016@1:28"}, /* a default value, an argument by name */
    {"program p; procedure q(a: Int32 := 1); begin end; begin q(a => 2); "
     "end.",
     "(program p [(routine procedure q [(param [a] (tname int32 - -) 1)] - "
     "(body [] []))] [(callst (call q [(named a 2)]))])",
     ""},
    /* an array of two indices, an element: nested, the outer marked , */
    {"program p; var m: array[Int32 range 1..2, Int32 range 1..2] of Int32; "
     "begin m[1, 2] := 3; end.",
     "(program p [(var [m] (tarray , (tname int32 1 2) (tarray (tname int32 1 "
     "2) (tname int32 - -))) -)] [(assign (index (index , m 1) 2) 3)])",
     ""},
};

static void parse_string(const char *src, bool whole, char **tree,
                         char **errors)
{
    limba_source s;
    limba_source_init(&s);
    uint32_t f = limba_source_add(&s, "t.luxia", src, strlen(src));
    limba_report rep;
    limba_report_init(&rep, &s, 'L', 0);
    limba_lx lx;
    limba_lx_init(&lx);
    limba_lx_run(&lx, &s, f, &rep);
    limba_lx_ast t;
    limba_lx_ast_init(&t);
    if (whole)
        limba_lx_parse(&t, &lx, &s, &rep);
    else
        limba_lx_parse_expr(&t, &lx, &s, &rep);
    size_t n;
    FILE *out = open_memstream(tree, &n);
    limba_lx_ast_show(out, &t, &lx, t.root, -1);
    fclose(out);
    out = open_memstream(errors, &n);
    for (uint32_t i = 0; i < rep.count; i++) {
        limba_where w;
        if (!limba_source_where(&s, rep.item[i].loc, &w))
            w.line = w.col = 0;
        fprintf(out, "%sL%04u@%u:%u", i ? " " : "", rep.item[i].code, w.line,
                w.col);
    }
    fclose(out);
    limba_lx_ast_free(&t);
    limba_lx_free(&lx);
    limba_report_free(&rep);
    limba_source_free(&s);
}

static int test_parser(const parse_case *cases, size_t count, bool whole,
                       const char *what)
{
    int failures = 0;
    for (size_t i = 0; i < count; i++) {
        char *tree, *errors;
        parse_string(cases[i].src, whole, &tree, &errors);
        if (strcmp(tree, cases[i].tree) || strcmp(errors, cases[i].errors)) {
            fprintf(stderr,
                    "test_luxia: %s case %zu\n  tree     %s\n  expected "
                    "%s\n  errors   %s\n  expected %s\n",
                    what, i, tree, cases[i].tree, errors, cases[i].errors);
            failures++;
        }
        free(tree);
        free(errors);
    }
    return failures;
}

#define COUNT(a) (sizeof(a) / sizeof((a)[0]))

/* the semantic phase: a program and the diagnoses it must give */
typedef struct {
    const char *src;
    const char *errors;
} sema_case;

static const sema_case sema_cases[] =
    {
        /* a program that uses most of Luxia 0 */
        {"program P;\n"
         "const\n"
         "  N = 10;\n"
         "  Half = N div 2;\n"
         "  Pi: Float64 = 3.141592653589793;\n"
         "  Exact: Boolean = 0.1 + 0.2 = 0.3;\n"
         "type\n"
         "  Colore = (Rosso, Verde, Blu);\n"
         "  Indice = Int32 range 1..N;\n"
         "  Vettore = array[Indice] of Float64;\n"
         "  PNodo = ^Nodo;\n"
         "  Nodo = record\n"
         "    valore: Int64;\n"
         "    next: PNodo;\n"
         "  end;\n"
         "  Metri = new Float64;\n"
         "var\n"
         "  v: Vettore;\n"
         "  c: Colore := Verde;\n"
         "  m: Metri;\n"
         "  p: PNodo := nil;\n"
         "  s: String := \"ciao\" & ' ' & \"mondo\";\n"
         "  b: Bits32 := 0xFF;\n"
         "function Somma(a: array[Int32 range <>] of Float64): Float64;\n"
         "var t: Float64 := 0.0;\n"
         "begin\n"
         "  for var i := low(a) to high(a) do\n"
         "    t := t + a[i];\n"
         "  end;\n"
         "  return t;\n"
         "end Somma;\n"
         "procedure Riempi(var a: Vettore; out n: Int32);\n"
         "begin\n"
         "  for var i: Int32 := 1 to 10 do\n"
         "    a[i] := Float64(i) * 0.5;\n"
         "  end;\n"
         "  n := 10;\n"
         "end;\n"
         "begin\n"
         "  var n: Int32;\n"
         "  Riempi(v, n);\n"
         "  writeln(\"somma = \", Somma(v):0:3, \" n = \", n, Half);\n"
         "  m := Metri(2.5);\n"
         "  p := new(Nodo);\n"
         "  p.valore := 42;\n"
         "  p.next := nil;\n"
         "  case c of\n"
         "    when Rosso: writeln(\"r\");\n"
         "    when Verde, Blu: writeln(\"vb\");\n"
         "  end;\n"
         "  b := (b shl 4) xor Bits32(0x0F);\n"
         "  if s[1] = 99 and n in 1..10 and c in Colore then\n"
         "    dispose(p);\n"
         "  end;\n"
         "  while n > 0 do\n"
         "    n := n - 1;\n"
         "    exit when n = 5;\n"
         "  end;\n"
         "  var k: Int32 := 3;\n"
         "  var a: array[Int32 range 1..k] of Byte;\n"
         "  a[1] := 2;\n"
         "  const Z = Pi * 2.0;\n"
         "  writeln(sqrt(m / Metri(2.0)) > Metri(Z));\n"
         "end P.",
         ""},
        /* names */
        {"program p; begin x := 1; end.", "L0021@1:18"},
        {"program p; var Conto: Int32 := 0; begin conto := 1; end.",
         "L0022@1:41"},
        {"program p; var a: Int32; a: Int64; begin end.",
         "L0023@1:26 L0000@1:16"},
        {"program p; var writeln: Int32; begin end.", "L0023@1:16"},
        {"program p; const A = B; const B = 1; begin end.",
         "L0024@1:22 L0000@1:31"},
        {"program p; type T = S; S = T; begin end.", "L0047@1:17"},
        {"program p; type R = record x: R; end; begin end.", "L0047@1:31"},
        /* types of operands */
        {"program p; var a: Int32; b: Int64; begin a := b; end.", "L0027@1:47"},
        {"program p; var a: Int32; b: Int64; begin a := a + b; end.",
         "L0027@1:49"},
        {"program p; var a: Int8 := 300; begin end.", "L0029@1:27"},
        {"program p; const A: Int8 = 100 + 100; begin end.", "L0029@1:32"},
        {"program p; begin var x := 0; end.", "L0033@1:27"},
        {"program p; var u: UInt32 := 1; begin u := -u; end.", "L0028@1:43"},
        {"program p; var a: Int32 := 7 / 2; begin end.", "L0028@1:30"},
        {"program p; var a: UInt32 := 1; begin a := a shl 2; end.",
         "L0028@1:45"},
        {"program p; var f: Float32 := 16777217; begin end.", "L0029@1:30"},
        {"program p; const Z: Float32 = 1e39; begin end.", "L0029@1:31"},
        {"program p; type B = array[Int64 range 1..4294967296] of Byte; "
         "begin end.",
         "L0029@1:21"},
        {"program p; type B = array[Int64 range 1..4294967295] of Byte; "
         "begin end.",
         ""},
        {"program p; type W = array[Int64 range 1..1073741824] of Int32; "
         "begin end.",
         "L0029@1:21"},
        {"program p; type H = array[Int64 range 1..2147483648] of Byte; "
         "type R = record a, b: H; end; begin end.",
         "L0029@1:72"},
        {"program p; type R = record a: array[Int64 range 1..4294967288] "
         "of Byte; b: Int32; end; begin end.",
         ""},
        {"program p; type R = record a: array[Int64 range 1..4294967289] "
         "of Byte; b: Int32; end; begin end.",
         "L0029@1:21"},
        {"program p; type R = record b: Int32; a: array[Int64 range "
         "1..4294967291] of Byte; end; begin end.",
         "L0029@1:21"},
        {"program p; type Row = array[Int64 range 1..65536] of Byte; "
         "type M = array[Int64 range 1..65536] of Row; begin end.",
         "L0029@1:69"},
        {"program p; type M = array[Int64 range 1..65536, Int64 range "
         "1..65536] of Byte; begin end.",
         "L0029@1:21"},
        {"program p; type B = array[Int64] of Byte; begin end.",
         "L0029@1:21"},
        {"program p; procedure f(a: array[Int64 range <>] of Byte); "
         "begin end; begin f({1..5000000000: 0}); end.",
         "L0029@1:78"},
        {"program p; var n: Int64 := 5000000000; begin var a: "
         "array[Int64 range 1..n] of Byte; end.",
         ""},
        /* a typed constant, or a component of one, is never a var or out
           argument, of C too: C only reads what it is given (§ 10.4) */
        {"program p; type R = record a, b: Int32; end; V = array[Int32 "
         "range 1..2] of Int32; pragma convention(c, R); procedure "
         "SetA(var x: Int32); external \"libc.so.6\"; procedure GetA(out "
         "x: Int32); external \"libc.so.6\"; procedure SetR(var r: R); "
         "external \"libc.so.6\"; procedure SetV(var v: array[Int32 "
         "range <>] of Int32); external \"libc.so.6\"; const C: R = {a: "
         "1; b: 2}; D: V = {3, 4}; W: array[Int32 range 1..1] of R = "
         "{{a: 5; b: 6}}; begin SetA(C.a); end.",
         "L0034@1:441"},
        {"program p; type R = record a, b: Int32; end; V = array[Int32 "
         "range 1..2] of Int32; pragma convention(c, R); procedure "
         "SetA(var x: Int32); external \"libc.so.6\"; procedure GetA(out "
         "x: Int32); external \"libc.so.6\"; procedure SetR(var r: R); "
         "external \"libc.so.6\"; procedure SetV(var v: array[Int32 "
         "range <>] of Int32); external \"libc.so.6\"; const C: R = {a: "
         "1; b: 2}; D: V = {3, 4}; W: array[Int32 range 1..1] of R = "
         "{{a: 5; b: 6}}; begin GetA(D[1]); end.",
         "L0034@1:441"},
        {"program p; type R = record a, b: Int32; end; V = array[Int32 "
         "range 1..2] of Int32; pragma convention(c, R); procedure "
         "SetA(var x: Int32); external \"libc.so.6\"; procedure GetA(out "
         "x: Int32); external \"libc.so.6\"; procedure SetR(var r: R); "
         "external \"libc.so.6\"; procedure SetV(var v: array[Int32 "
         "range <>] of Int32); external \"libc.so.6\"; const C: R = {a: "
         "1; b: 2}; D: V = {3, 4}; W: array[Int32 range 1..1] of R = "
         "{{a: 5; b: 6}}; begin SetR(C); end.",
         "L0034@1:441"},
        {"program p; type R = record a, b: Int32; end; V = array[Int32 "
         "range 1..2] of Int32; pragma convention(c, R); procedure "
         "SetA(var x: Int32); external \"libc.so.6\"; procedure GetA(out "
         "x: Int32); external \"libc.so.6\"; procedure SetR(var r: R); "
         "external \"libc.so.6\"; procedure SetV(var v: array[Int32 "
         "range <>] of Int32); external \"libc.so.6\"; const C: R = {a: "
         "1; b: 2}; D: V = {3, 4}; W: array[Int32 range 1..1] of R = "
         "{{a: 5; b: 6}}; begin SetV(D); end.",
         "L0034@1:441"},
        {"program p; type R = record a, b: Int32; end; V = array[Int32 "
         "range 1..2] of Int32; pragma convention(c, R); procedure "
         "SetA(var x: Int32); external \"libc.so.6\"; procedure GetA(out "
         "x: Int32); external \"libc.so.6\"; procedure SetR(var r: R); "
         "external \"libc.so.6\"; procedure SetV(var v: array[Int32 "
         "range <>] of Int32); external \"libc.so.6\"; const C: R = {a: "
         "1; b: 2}; D: V = {3, 4}; W: array[Int32 range 1..1] of R = "
         "{{a: 5; b: 6}}; begin SetA(W[1].b); end.",
         "L0034@1:441"},
        {"program p; type R = record a, b: Int32; end; V = array[Int32 "
         "range 1..2] of Int32; pragma convention(c, R); procedure "
         "SetA(var x: Int32); external \"libc.so.6\"; procedure GetA(out "
         "x: Int32); external \"libc.so.6\"; procedure SetR(var r: R); "
         "external \"libc.so.6\"; procedure SetV(var v: array[Int32 "
         "range <>] of Int32); external \"libc.so.6\"; const C: R = {a: "
         "1; b: 2}; D: V = {3, 4}; W: array[Int32 range 1..1] of R = "
         "{{a: 5; b: 6}}; begin SetR(W[1]); end.",
         "L0034@1:441"},
        {"program p; const D = 1 div 0; begin end.", "L0032@1:24"},
        {"program p; begin if 1 then end; end.", "L0027@1:21"},
        {"program p; var s: String := String(1); begin end.", "L0039@1:29"},
        /* variables, constants, calls */
        {"program p; const C = 1; begin C := 2; end.", "L0034@1:31"},
        {"program p; begin for var i: Int32 := 1 to 2 do i := 3; end; end.",
         "L0034@1:48"},
        {"program p; procedure q(a: Int32); begin a := 1; end; begin end.",
         "L0034@1:41"},
        {"program p; var s: String := \"a\"; begin s[1] := 65; end.",
         "L0034@1:41"},
        {"program p; var a: Int32; const B = a; begin end.", "L0030@1:36"},
        {"program p; procedure q(a: Int32); begin end; begin q(); end.",
         "L0035@1:52"},
        {"program p; function f(): Int32; begin return 1; end; begin f(); end.",
         "L0037@1:60"},
        {"program p; procedure q(); begin end; var x: Int32 := q(); begin end.",
         "L0038@1:54"},
        {"program p; var s: String := str(1:2); begin end.", "L0048@1:33"},
        {"program p; var a: array[Int32 range <>] of Int32; begin end.",
         "L0049@1:19"},
        {"program p; var n: Int32 := 3; var a: array[Int32 range 1..n] of Int32;"
         " begin end.",
         "L0051@1:44"},
        /* the pragmas and the names of the checks (§ 9) */
        {"program p; pragma sopress(range_check); begin end.", "L0057@1:19"},
        {"program p; pragma suppress(range_chek, index_check); begin end.",
         "L0058@1:28"},
        /* an object reached through a pointer is no var argument, nor an
           out record or array (§ 3.10) */
        {"program p; type R = record a: Int32; s: String; end; var q: ^R; "
         "procedure f(var x: Int32); begin x := 1; end f; begin q := new(R); "
         "f(q.a); end.",
         "L0059@1:135"},
        {"program p; type R = record a: Int32; end; var q: ^R; procedure g(var "
         "v: R); begin v.a := 1; end g; begin q := new(R); g(q^); end.",
         "L0059@1:122"},
        {"program p; type R = record a: Int32; end; var q: ^R; procedure h(out "
         "v: R); begin v.a := 1; end h; begin q := new(R); h(q^); end.",
         "L0059@1:122"},
        /* records name every field, in order; once each; arrays positional or
           by index, complete (§ 6.8) */
        {"program p; type V3 = record x, y, z: Float64; end; Colour = (Red, Green, Blue); Row = array[Int32 range 1..4] of Float64; var v: V3 := {y: 1.0; x: 2.0; z: 0.0}; begin end.",
         "L0085@1:145"},
        {"program p; type V3 = record x, y, z: Float64; end; Colour = (Red, Green, Blue); Row = array[Int32 range 1..4] of Float64; var v: V3 := {x: 1.0; z: 2.0}; begin end.",
         "L0081@1:136"},
        {"program p; type V3 = record x, y, z: Float64; end; Colour = (Red, Green, Blue); Row = array[Int32 range 1..4] of Float64; var v: V3 := {x: 1.0, y: 2.0, z: 3.0}; begin end.",
         "L0083@1:136"},
        {"program p; type V3 = record x, y, z: Float64; end; Colour = (Red, Green, Blue); Row = array[Int32 range 1..4] of Float64; var v: V3 := {1.0; 2.0; 3.0}; begin end.",
         "L0083@1:137"},
        {"program p; type V3 = record x, y, z: Float64; end; Colour = (Red, Green, Blue); Row = array[Int32 range 1..4] of Float64; var v: V3 := {x: 1.0; x: 2.0; y: 0.0; z: 0.0}; begin end.",
         "L0082@1:145"},
        {"program p; type V3 = record x, y, z: Float64; end; Colour = (Red, Green, Blue); Row = array[Int32 range 1..4] of Float64; var v: V3 := {x: 1.0; y: 2.0; w: 3.0; z: 0.0}; begin end.",
         "L0040@1:153"},
        {"program p; type V3 = record x, y, z: Float64; end; Colour = (Red, Green, Blue); Row = array[Int32 range 1..4] of Float64; var r: Row := {1.0, 2.0, 3.0}; begin end.",
         "L0084@1:137"},
        {"program p; type V3 = record x, y, z: Float64; end; Colour = (Red, Green, Blue); Row = array[Int32 range 1..4] of Float64; var r: Row := {1.0, 2.0, 3.0, 4.0, 5.0}; begin end.",
         "L0084@1:137"},
        {"program p; type V3 = record x, y, z: Float64; end; Colour = (Red, Green, Blue); Row = array[Int32 range 1..4] of Float64; var r: Row := {1.0, 2.0, 3.0, 4.0, else 0.0}; begin end.",
         "L0083@1:158"},
        {"program p; type V3 = record x, y, z: Float64; end; Colour = (Red, Green, Blue); Row = array[Int32 range 1..4] of Float64; var r: Row := {1: 1.0, 2: 2.0, 4: 4.0}; begin end.",
         "L0081@1:137"},
        {"program p; type V3 = record x, y, z: Float64; end; Colour = (Red, Green, Blue); Row = array[Int32 range 1..4] of Float64; var r: Row := {1: 1.0, 1: 2.0, else 0.0}; begin end.",
         "L0082@1:146"},
        {"program p; type V3 = record x, y, z: Float64; end; Colour = (Red, Green, Blue); Row = array[Int32 range 1..4] of Float64; var n: Int32 := 1; r: Row := {n: 1.0, else 0.0}; begin end.",
         "L0030@1:153"},
        {"program p; type V3 = record x, y, z: Float64; end; Colour = (Red, Green, Blue); Row = array[Int32 range 1..4] of Float64; var r: Row := {1, 2: 1.0, else 0.0}; begin end.",
         "L0083@1:141"},
        {"program p; type V3 = record x, y, z: Float64; end; Colour = (Red, Green, Blue); Row = array[Int32 range 1..4] of Float64; var r: Row := {else 0.0, 1: 1.0}; begin end.",
         "L0083@1:138"},
        {"program p; type V3 = record x, y, z: Float64; end; Colour = (Red, Green, Blue); Row = array[Int32 range 1..4] of Float64; var r: Row := {5: 1.0, else 0.0}; begin end.",
         "L0029@1:138"},
        {"program p; type V3 = record x, y, z: Float64; end; Colour = (Red, Green, Blue); Row = array[Int32 range 1..4] of Float64; var c: Int32 := {1}; begin end.",
         "L0083@1:139"},
        {"program p; type V3 = record x, y, z: Float64; end; Colour = (Red, Green, Blue); Row = array[Int32 range 1..4] of Float64; var g: array[Colour] of Int32 := {Red: 1; Green: 2; Blue: 3}; begin end.",
         "L0083@1:156"},
        {"program p; type V3 = record x, y, z: Float64; end; Colour = (Red, Green, Blue); Row = array[Int32 range 1..4] of Float64; const O: V3 = {x: 0.0; y: 0.0; z: 0.0}; C: array[Int32 range 1..2] of V3 = {O, O}; begin end.",
         "L0030@1:198"},
        {"program p; type V3 = record x, y, z: Float64; end; Colour = (Red, Green, Blue); Row = array[Int32 range 1..4] of Float64; var n: Float64 := 1.0; const O: V3 = {x: n; y: 0.0; z: 0.0}; begin end.",
         "L0030@1:160"},
        {"program p; type V3 = record x, y, z: Float64; end; Colour = (Red, Green, Blue); Row = array[Int32 range 1..4] of Float64; const O: V3 = {x: 0.0; y: 0.0; z: 0.0}; procedure P(); begin O.x := 1.0; end; begin end.",
         "L0034@1:184"},
        /* a comparison as an element goes in parentheses (§ 6.8) */
        {"program p; var c: array[Int32 range 1..2] of Boolean := {1 < 2, true}; begin end.",
         "L0010@1:60"},
        /* an aggregate for an open array: from 0 if the index has it, no
           further than its last value (§ 6.8) */
        {"program p; procedure P(w: array[Int8 range <>] of Int32); begin end P; begin P({0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}); end.",
         "L0084@1:80"},
        /* records and arrays compared whole: the same type, an open operand
           with what could be passed to it, an aggregate typed by the other
           operand; no order (§ 6.2) */
        {"program p; type Va = record x: Int32; end; Wa = record x: Int32; end; var v: Va; w: Wa; begin if v = w then end; end.",
         "L0027@1:100"},
        {"program p; type Va = record x: Int32; end; var v: Va; begin if v < v then end; end.",
         "L0028@1:66"},
        {"program p; type Va = record x: Int32; end; begin if {x: 1} = {x: 1} then end; end.",
         "L0033@1:53 L0033@1:62"},
        {"program p; procedure P(s: array[Int32 range <>] of Int32; u: array[Int32 range <>] of Int64); begin if s = u then end; end P; begin end.",
         "L0027@1:106"},
        {"program p; procedure P(s: array[Int32 range <>] of Int32; t: array[Int64 range <>] of Int32); begin if s = t then end; end P; begin end.",
         "L0027@1:106"},
        {"program p; type Va = record x: Int32; end; var v: Va; begin if v = 1 then end; end.",
         "L0027@1:66"},
        {"program p; var i: Int32; s: String; begin if i = s then end; end.",
         "L0027@1:48"},
        {"program p; procedure P(n: Int32); var a: array[Int32 range 1..n] of Int32; var b: array[Int32 range 1..n] of Int32; begin if a = b then end; end P; begin end.",
         "L0027@1:128"},
        {"program p; var a: array[Int32 range 1..2] of Int32; b: array[Int32 range 1..2] of Int32; begin if a = b then end; end.",
         "L0027@1:101"},
        {"program p; var i: Int32; begin if i = {1} then end; end.",
         "L0083@1:39"},
        {"program p; procedure P(s: array[Int32 range <>] of Int32); begin if s = {1, else 0} then end; end P; begin end.",
         "L0083@1:77"},
        /* p^.x and p^[i]: one form, p.x and p[i] (§ 3.10) */
        {"program p; type R = record a: Int32; end; var q: ^R; begin q := "
         "new(R); q^.a := 1; end.",
         "L0063@1:75"},
        {"program p; type A = array[Int32 range <>] of Int32; begin var q := "
         "new(A range 1..3); q^[1] := 1; end.",
         "L0063@1:89"},
        /* arrays made by new (§ 3.10, § 9.7) and move (§ 9.5) */
        {"program p; type R = record x: Int32; end; procedure s(r: R); begin "
         "end s; begin var q := new(R); s(q^); end.",
         "L0059@1:101"},
        /* arrays whose length is known at run time, assigned whole
           (§ 7.1): p^ only to such a target, lengths known and different,
           the rule of the comparison, written, aggregates of one index */
        {"program p; type A = array[Int32 range <>] of Int32; begin var p := new(A range 1..3); var a: array[Int32 range 1..3] of Int32; a := p^; end.",
         "L0049@1:134"},
        {"program p; procedure P(n: Int32); var m: array[Int32 range 1..n, Int32 range 1..3] of Int32; var f: array[Int32 range 1..2, Int32 range 1..4] of Int32; var g: array[Int32 range 1..5, Int32 range 1..3] of Int32; begin m := f; m := g; end P; begin end.",
         "L0113@1:223"},
        {"program p; procedure P(var a: array[Int32 range <>] of Int32; b: array[Int32 range 1..2] of Int64; c: array[Int64 range 1..2] of Int32); begin a := b; a := c; end P; begin end.",
         "L0027@1:149 L0027@1:157"},
        {"program p; procedure P(a: array[Int32 range <>] of Int32; b: array[Int32 range 1..2] of Int32); var f: array[Int32 range 1..2] of Int32; begin a := b; f := a; end P; begin end.",
         "L0034@1:144 L0027@1:157"},
        {"program p; procedure P(var m: array[Int32 range <>, Int32 range <>] of Int32); begin m := {{1}}; end P; begin end.",
         "L0054@1:91"},
        {"program p; type A = array[Int32 range <>] of Int32; begin var p := "
         "new(A); end.",
         "L0049@1:68"},
        {"program p; type A = array[Int32 range <>] of Int32; B = "
         "array[Int32 range <>] of Int64; begin var p := new(A range 1..3); "
         "var q := new(B range 1..3); move(p^, 1, q^, 1, 3); end.",
         "L0027@1:164"},
        {"program p; type A = array[Int32 range <>] of Int32; procedure f(a: "
         "A); begin move(a, low(a), a, low(a), 0); end f; begin end.",
         "L0034@1:94"},
        /* translate, reverse, occurrences (§ 9.5): a String is not written,
           the table is indexed by Byte and holds Bytes, the elements are
           Bytes, reverse takes an array, written, the pattern holds Bytes,
           the names are the language's */
        {"program p; type T = array[Byte] of Byte; var tb: T; s: String; begin translate(s, 1, 1, tb); end.",
         "L0027@1:80"},
        {"program p; type T = array[Byte] of Byte; var tb: T; u: array[Int32 range 0..255] of Byte; a: array[Int32 range 1..3] of Byte; begin translate(a, 1, 3, u); end.",
         "L0027@1:152"},
        {"program p; type T = array[Byte] of Byte; var tb: T; type S = Byte range 0..9; var a: array[Int32 range 1..3] of S; begin translate(a, 1, 3, tb); end.",
         "L0027@1:132"},
        {"program p; type T = array[Byte] of Byte; var tb: T; n: Int64; begin reverse(n, 1, 1); end.",
         "L0027@1:77"},
        {"program p; type A = array[Int32 range <>] of Int32; procedure f(a: "
         "A); begin reverse(a, low(a), 0); end f; begin end.",
         "L0034@1:86"},
        {"program p; var a: array[Int32 range 1..3] of Byte; q: array[Int32 "
         "range 1..3] of Int32; n: Int64; begin n := occurrences(a, 1, 3, q); "
         "end.",
         "L0027@1:131"},
        {"program p; var reverse: Int32; begin end.", "L0023@1:16"},
        {"program p; type T = array[Byte] of Byte; var q: ^T; n: Int64; a: "
         "array[Int8 range -2..2] of Byte; m: Int64; begin q := new(T); "
         "translate(a, -2, 5, q^); n := occurrences(\"abab\", 1, 4, \"ab\"); m "
         ":= occurrences(a, -2, 5, a); end.",
         ""},
        /* readbytes and writebytes (§ 9.1, § 9.2): an array of Bytes read
           into, written; a String only written; the result used; 141 is the
           status of a closed output */
        {"program p; var a: array[Int32 range 1..3] of Byte; n: Int64; s: String; begin n := readbytes(s, 1, 1); end.",
         "L0027@1:94"},
        {"program p; var a: array[Int32 range 1..3] of Int32; begin writebytes(a, 1, 3); end.",
         "L0027@1:70"},
        {"program p; type S = Byte range 0..9; var a: array[Int32 range 1..3] of S; n: Int64; begin n := readbytes(a, 1, 3); end.",
         "L0027@1:106"},
        {"program p; type A = array[Int32 range <>] of Byte; procedure f(a: A); var n: Int64; begin n := readbytes(a, low(a), 0); end f; begin end.",
         "L0034@1:106"},
        {"program p; var a: array[Int32 range 1..3] of Byte; n: Int64; s: String; begin readbytes(a, 1, 3); end.",
         "L0037@1:79"},
        {"program p; var writebytes: Int32; begin end.", "L0023@1:16"},
        {"program p; type Bs = array[Int32 range <>] of Byte; var q: ^Bs; n: Int64; m: Int64; begin q := new(Bs range 1..4); m := readbytes(q^, 1, 4); writebytes(q^, 1, m); writebytes(\"abc\", 2, 2); n := 1; end.",
         ""},
        {"program p; begin halt(141); end.", "L0055@1:23"},
        {"program p; type R = record s: String; end; var q: ^R; b: Boolean; "
         "begin q := new(R); b := readline(q.s); end.",
         "L0059@1:101"},
        {"program p; type R = record a: Int32; end; var q: ^R; b: Boolean; "
         "begin q := new(R); b := val(\"1\", q.a); end.",
         "L0059@1:100"},
        /* statements */
        {"program p; type Col = (A, B, D); var c: Col; begin case c of when A: "
         "c := B; end; end.",
         "L0044@1:52"},
        {"program p; var c: Int32; begin case c of when 1..5: c := 1; when 3: "
         "c := 2; else c := 3; end; end.",
         "L0043@1:66"},
        {"program p; begin exit; end.", "L0045@1:18"},
        {"program p; procedure q(); begin return 1; end; begin end.",
         "L0046@1:33"},
        {"program p; function f(): Int32; begin return; end; begin end.",
         "L0046@1:39"},
        /* 1 is the exit status of the errors at run time */
        {"program p; begin halt(1); end.", "L0055@1:23"},
        {"program p; begin halt(256); end.", "L0055@1:23"},
        /* a width from 0, decimals from 0 to 100, arguments from 1 */
        {"program p; var x: Int32 := 1; begin writeln(x:-1); end.",
         "L0029@1:47"},
        {"program p; var r: Float64 := 1.0; begin writeln(r:5:101); end.",
         "L0029@1:53"},
        {"program p; begin writeln(arg(0)); end.", "L0029@1:30"},
        /* the name after end is written as declared (§ 2.2) */
        {"program p; procedure Show(); begin end show; begin end p.",
         "L0022@1:40"},
        {"program p; begin end P.", "L0022@1:22"},
        /* a file that is not UTF-8: one error, no echo from the parser */
        {"program p; \xff begin end.", "L0001@1:12"},
        /* ord of a character, a Boolean or an enumeration only; low and high
           of a discrete type */
        {"program p; var x: Int32 := 1; begin writeln(ord(x)); end.",
         "L0027@1:49"},
        {"program p; begin writeln(low(Float64)); end.", "L0027@1:30"},
        /* open arrays: index of the same base, same elements, bounds inside a
           range, only for parameters */
        {"program p; var b: array[Int16 range 1..2] of Int8; procedure Q(v: "
         "array[Int32 range <>] of Int8); begin end Q; begin Q(b); end.",
         "L0027@1:120"},
        {"program p; type S = Int32 range 1..10; var a: array[Int32 range 0..20] "
         "of Int8; procedure P(v: array[S range <>] of Int8); begin end P; begin "
         "P(a); end.",
         "L0029@1:145"},
        {"program p; var y: Int32 range <>; begin end.", "L0049@1:19"},
        {"program p; type V = array[Int8 range <>] of Int8; function F(): V; "
         "begin end F; begin end.",
         "L0049@1:65"},
        /* the boundary with C (§ 3.13, § 8.5, § 10.4): what does not cross,
           the pragmas written wrong, the restriction, the opaque pointer */
        {"program p; procedure P(s: String); external \"c\"; begin end.",
         "L0060@1:27"},
        {"program p; function F(): Boolean; external \"c\"; begin end.",
         "L0060@1:26"},
        {"program p; type R = record a: CInt; end; procedure P(r: R); external \"c\"; begin end.",
         "L0060@1:57"},
        {"program p; type R = record a: CInt; end; pragma convention(c, R); type Q = ^R; procedure P(q: Q); external \"c\"; begin end.",
         "L0060@1:95"},
        {"program p; type S = Int32 range 1..9; procedure P(s: S); external \"c\"; begin end.",
         "L0060@1:54"},
        {"program p; type R = record a: String; end; pragma convention(c, R); begin end.",
         "L0060@1:65"},
        {"program p; type R = record a: CInt; end; pragma convention(ada, R); begin end.",
         "L0062@1:42"},
        {"program p; type R = record a: CInt; end; pragma convention(c, Int32); begin end.",
         "L0062@1:63"},
        {"program p; pragma restrictions(no_heap); begin end.", "L0062@1:12"},
        {"program p; pragma restrictions(no_external); procedure P(); external \"c\"; begin end.",
         "L0061@1:56"},
        {"program p; pragma restrictions(no_external); var s: CString; begin end.",
         "L0061@1:53"},
        {"program p; type R = record a: CInt; end; begin pragma convention(c, R); end.",
         "L0062@1:55"},
        {"program p; var q: CPointer; begin q := q + 1; end.", "L0027@1:44"},
        {"program p; var q: CPointer; i: Int64; begin i := Int64(q); end.",
         "L0039@1:50"},
        {"program p; type TA = new CPointer; TB = new CPointer; var x: TA; y: TB; begin x := y; end.",
         "L0027@1:84"},
        {"program p; var c: CInt; i: Int32 := 1; begin c := i; end.",
         "L0027@1:51"},
        {"program p; var s: String; begin writeln(cvalue(s)); end.",
         "L0027@1:48"},
        {"program p; procedure P(); external name \"x\"; begin end.",
         "L0010@1:36"},
        {"program p; var q: CPointer; begin writeln(q^); end.", "L0042@1:44"},
        /* BigInt: not discrete, not bits, no range, no mixing, no
        real constant, the limit of the constants */
        {"program p; type R = BigInt range 1..10; begin end.", "L0050@1:21"},
        {"program p; var a: array[BigInt] of Int32; begin end.", "L0027@1:25"},
        {"program p; var b: BigInt := 2; i: Int32 := 2; begin i := i ** b; end.",
         "L0028@1:63"},
        {"program p; var b: BigInt := 2; begin b := b shl 1; end.",
         "L0028@1:45"},
        {"program p; var b: BigInt := 65; begin writeln(chr(b)); end.",
         "L0027@1:51"},
        {"program p; var b: BigInt := 2; i: Int64 := 2; begin b := b + i; end.",
         "L0027@1:60"},
        {"program p; var b: BigInt := 1.5; begin end.", "L0027@1:29"},
        {"program p; const C: BigInt = 2 ** 20000; begin end.", "L0031@1:32"},
        /* ** with a real exponent (§ 6.3): the type of the base, an
           integer base takes none, two constants without a type need
           one, constants that give no constant */
        {"program p; var x: Float64 := 2.0; begin writeln(x ** Float32(2.0)); end.",
         "L0028@1:54"},
        {"program p; var i: Int64 := 2; begin writeln(i ** 0.5); end.",
         "L0028@1:50"},
        {"program p; const C = 2.0 ** 0.5; begin end.", "L0033@1:26"},
        {"program p; begin writeln(2.0 ** 0.5); end.", "L0033@1:30"},
        {"program p; var r: Float64 := 2.0 ** 0.5; begin end.", ""},
        {"program p; const C: Float64 = Float64(0.0) ** (-1.0); begin end.",
         "L0032@1:44"},
        {"program p; const C: Float64 = Float64(-8.0) ** (1.0 / 3.0); begin "
         "end.",
         "L0029@1:45"},
        {"program p; const C: Float32 = Float32(10.0) ** 40.0; begin end.",
         "L0029@1:45"},
        {"program p; const C: Float64 = Float64(-1e-200) ** 3.0; begin end.",
         "L0029@1:48"},
        {"program p; var b: BigInt := 2; begin case b of when 1: writeln(1); else writeln(2); end; end.",
         "L0027@1:43"},
        {"program p; var b: BigInt := 2; begin b := succ(b); end.",
         "L0027@1:48"},
        {"program p; var b: BigInt := 2; begin for var i: BigInt := 1 to b do end; end.",
         "L0027@1:59"},
        {"program p; var b: BigInt := 2; begin b := b and b; end.",
         "L0028@1:45"},
        {"program p; var b: BigInt := 2; begin writeln(b / b); end.",
         "L0028@1:48"},
        {"program p; var b: BigInt := 2; begin writeln(low(BigInt)); end.",
         "L0027@1:50"}, /* arguments by name and default values (Luxia 1, step
                           1) */
        {"program p; procedure q(a: Int32; b: Int32 := 0); begin end; begin q(1); q(1, 2); q(a => 1); q(b => 2, a => 1); q(1, b => 2); end.",
         ""},
        {"program p; procedure q(a: Int32; b: Int32 := 0); begin end; begin q(b => 1, 2); end.",
         "L0086@1:77 L0089@1:67"},
        {"program p; procedure q(a: Int32; b: Int32 := 0); begin end; begin q(c => 1); end.",
         "L0087@1:69 L0089@1:67"},
        {"program p; procedure q(a: Int32; b: Int32 := 0); begin end; begin q(1, a => 2); end.",
         "L0088@1:72"},
        {"program p; procedure q(a: Int32; b: Int32 := 0); begin end; begin q(b => 2); end.",
         "L0089@1:67"},
        {"program p; procedure q(a: Int32; b: Int32 := 0); begin end; begin q(A => 2); end.",
         "L0022@1:69"},
        {"program p; procedure q(a: Int32; b: Int32 := 0); begin end; begin q(1 + 1 => 2); end.",
         "L0087@1:71 L0089@1:67"},
        {"program p; begin writeln(x => 1); end.", "L0090@1:26"},
        {"program p; var x: Int32; begin x := Int32(v => 1); end.",
         "L0090@1:43"},
        {"program p; procedure q(a: Int32; b: Int32 := 0); begin end; begin q(); q(1, 2, 3); end.",
         "L0035@1:67 L0035@1:72"},
        {"program p; procedure q(var a: Int32 := 1); begin end; begin end.",
         "L0091@1:40"},
        {"program p; procedure q(out a: Int32 := 1); begin a := 2; end; begin end.",
         "L0091@1:40"},
        {"program p; procedure q(a: Int32 := 1; b: Int32); begin end; begin end.",
         "L0091@1:39"},
        {"program p; procedure q(a: array[Int32 range <>] of Int32 := {1}); begin end; begin end.",
         "L0091@1:61"},
        {"program p; var n: Int32 := 3; procedure q(a: Int32 := n); begin end; begin end.",
         "L0030@1:55"},
        {"program p; procedure q(a: UInt8 := 300); begin end; begin end.",
         "L0029@1:36"},
        {"program p; procedure q(a: Int32 := \"x\"); begin end; begin end.",
         "L0027@1:36"},
        {"program p; type R = record x: Int32; end; var v: R; procedure q(a: R := v); begin end; begin end.",
         "L0030@1:73"},
        {"program p; type R = record x: Int32; end; const K: R = {x: 1}; procedure q(a: R := K; b: R := {x: 2}; c: String := \"s\"; d: BigInt := 7; e: ^R := nil); begin end; begin q(); end.",
         ""},
        {"program p; function f(a: Int32; b: Int32 := 1): Int32; begin return a + b; end; var x: Int32; begin x := f(b => 2); end.",
         "L0089@1:106"},
        /* arrays of more indices (Luxia 1, step 1) */
        {"program p; type Mt = array[Int32 range <>, Int32 range <>] of Int32; procedure q(m: Mt); begin end; begin q({{1, 2}, {3}}); end.",
         "L0084@1:118"},
        {"program p; type Mt = array[Int32 range <>, Int32 range <>] of Int32; type Vt = array[Int32 range 0..1] of Int32; var r: Vt; procedure q(m: Mt); begin end; begin q({r, r}); end.",
         "L0083@1:165 L0083@1:168"},
        {"program p; procedure q(n: Int32); var m: array[Int32 range 1..n, Int32 range 1..2] of Int32 := {{1, 2}}; begin end; begin end.",
         "L0054@1:96"},
        {"program p; type Mt = array[Int32 range <>, Int32 range <>] of Int32; var p: ^Mt; begin p := new(Mt range 1..2); end.",
         "L0092@1:93"},
        {"program p; type Vt = array[Int32 range <>] of Int32; var p: ^Vt; begin p := new(Vt range 1..2, 1..3); end.",
         "L0092@1:77"},
        {"program p; var n: Int32 := 2; m: array[Int32 range 1..n, Int32 range 1..2] of Int32; begin end.",
         "L0051@1:40"},
        {"program p; type Mt = array[Int32 range <>, Int32 range <>] of Int32; var p: ^Mt; begin p := new(Mt range 1..2, 1..2); writeln(p[1]); move(p^, 1, p^, 1, 1); end.",
         "L0092@1:128 L0027@1:140 L0027@1:147"},
        {"program p; type Mt = array[Int32 range <>, Int32 range <>] of Int32; "
         "function e(a, b: Mt): Boolean; begin return a = b; end; begin end.",
         ""},
        {"program p; type Gt = array[Int32 range 1..2, Int32 range 1..3] of Int32; var g: Gt; begin g[1, 2] := 3; writeln(g[1, 2], low(g, 2), high(g, 2), length(g, 2), length(g)); end.",
         ""},
        {"program p; type Gt = array[Int32 range 1..2, Int32 range 1..3] of Int32; var g: Gt; begin writeln(g[1]); end.",
         "L0092@1:100"},
        {"program p; type Gt = array[Int32 range 1..2, Int32 range 1..3] of Int32; var g: Gt; begin writeln(g[1][2]); end.",
         "L0092@1:100"},
        {"program p; type At = array[Int32 range 1..2] of array[Int32 range 1..3] of Int32; var a: At; begin writeln(a[1, 2]); end.",
         "L0092@1:109"},
        {"program p; procedure q(m: array[Int32 range <>, Int32 range 1..2] of Int32); begin end; begin end.",
         "L0092@1:49"},
        {"program p; type Gt = array[Int32 range 1..2, Int32 range 1..3] of Int32; var g: Gt; k: Int32 := 2; begin writeln(low(g, 3), high(g, k)); end.",
         "L0092@1:121 L0092@1:133"},
        {"program p; var a: array[Int32 range 1..2] of Int32; begin writeln(low(a, 1)); end.",
         "L0092@1:71"},
        {"program p; type Gt = array[Int32 range 1..2, Int32 range 1..3] of Int32; var g: Gt; procedure q(a: array[Int32 range <>] of Int32); begin end; begin q(g); end.",
         "L0027@1:152"},
        {"program p; type At = array[Int32 range 1..2] of array[Int32 range 1..3] of Int32; var a: At; procedure q(m: array[Int32 range <>, Int32 range <>] of Int32); begin end; begin q(a); end.",
         "L0027@1:177"},
        {"program p; procedure q(m: array[Int32 range <>, Int32 range <>] of Int32); begin end; begin q({{1}}); end.",
         ""},
        {"program p; type Gt = array[Int32 range 1..2, Int32 range 1..3] of Int32; var g: Gt; begin reverse(g, 1, 2); move(g, 1, g, 1, 1); end.",
         "L0027@1:99 L0027@1:114 L0027@1:120"},
        {"program p; type Mt = array[Int32 range <>, Int32 range <>] of Int32; var p: ^Mt; begin writeln(p[1, 1]); end.",
         ""},
        {"program p; var n: Int32 := 2; begin var m: array[Int32 range 1..n, Int32 range 1..2] of Int32; end.",
         ""},
        {"program p; type Gt = array[Int32 range 1..2, Int32 range 1..3] of Int32; var g: Gt; procedure q(m: array[Int32 range <>, Int64 range <>] of Int32); begin end; begin q(g); end.",
         "L0027@1:168"},
        {"program p; type Gt = array[Int32 range 1..2, Int32 range 1..3] of Int32; var g: Gt; procedure q(m: array[Int32 range <>, Int32 range 1..2] of Int32); begin end; begin end.",
         "L0092@1:122"},        /* overloading (Luxia 1, step 2) */
        {"program p; function M(a, b: Int32): Int32; overload; begin return a; end; function M(a, b: Float64): Float64; overload; begin return a; end; var i: Int32 := 1; f: Float64 := 1.0; begin writeln(M(i, i), M(f, f), M(Int32(1), 2), M(1.5, 2.5)); end.",
         ""},
        {"program p; procedure Q(a: Int32); overload; begin end; procedure Q(a: Float64); begin end; begin end.",
         "L0093@1:66 L0000@1:22"},
        {"program p; procedure Q(a: Int32); begin end; procedure Q(a: Float64); overload; begin end; begin end.",
         "L0093@1:22"},
        {"program p; procedure Q(a: Int32); overload; begin end; procedure Q(var a: Int32); overload; begin end; begin end.",
         "L0094@1:66 L0000@1:22"},
        {"program p; type S = Int32 range 1..10; procedure Q(a: Int32); overload; begin end; procedure Q(a: S); overload; begin end; begin end.",
         "L0094@1:94 L0000@1:50"},
        {"program p; procedure Q(a: Int32); overload; begin end; procedure Q(a: Int32; b: Int32 := 0); overload; begin end; begin end.",
         "L0094@1:66 L0000@1:22"},
        {"program p; type M = new Int32; procedure Q(a: Int32); overload; begin writeln(1); end; procedure Q(a: M); overload; begin writeln(2); end; var mv: M := 1; begin Q(mv); Q(Int32(1)); end.",
         ""},
        {"program p; procedure Q(a: Int32); overload; begin end; procedure Q(a: Float64); overload; begin end; begin Q(\"s\"); end.",
         "L0095@1:108 L0000@1:22 L0000@1:66"},
        {"program p; procedure Q(a: Int32); overload; begin end; procedure Q(a: Int64); overload; begin end; begin Q(1); end.",
         "L0096@1:106 L0000@1:22 L0000@1:66"},
        {"program p; procedure Q(a: Int32; b: Int64); overload; begin end; procedure Q(b: Int64; a: Int32); overload; begin end; var x: Int32 := 1; y: Int64 := 2; begin Q(x, y); Q(y, x); Q(a => x, b => y); end.",
         "L0096@1:178 L0000@1:22 L0000@1:76"},
        {"program p; function M(a: Int32): Int32; overload; begin return a; end; function M(a: Float64): Float64; overload; begin return a; end; var f: Float64 := M(1); begin end.",
         "L0096@1:154 L0000@1:21 L0000@1:81"},
        {"program p; procedure Q(a: Int32); overload; external \"c\" name \"q1\"; procedure Q(a: Float64); overload; external \"c\"; begin end.",
         "L0099@1:79"},
        {"program p; procedure Lone(); overload; begin end; begin Lone(); end.",
         "L0101@1:22"},
        /* one object given by two ways, one of which can change it (§ 8.1):
           by names, fields, constant indices, by name too; a variable of
           the file to a routine that writes it, itself or through its
           calls; then what stands: computed indices, other variables or
           fields, two in, a read only, move, an external routine */
        {"program p; type Pr = record a, b: Int32; end; Ar = array[Int32 range 1..3] of Int32; var q: Pr; procedure S(var x, y: Pr); begin x := y; end; begin S(q, q); end.",
         "L0102@1:154"},
        {"program p; var x: Int32; procedure Two(out m, n: Int32); begin m := 1; n := 2; end; begin Two(x, x); end.",
         "L0102@1:98"},
        {"program p; type Pr = record a, b: Int32; end; Ar = array[Int32 range 1..3] of Int32; var q: Pr; procedure Sh(r: Pr; var s: Int32); begin s := r.a; end; begin Sh(q, q.a); end.",
         "L0102@1:166"},
        {"program p; type Pr = record a, b: Int32; end; Ar = array[Int32 range 1..3] of Int32; var v: Ar; procedure W(var x, y: Int32); begin x := y; end; begin W(v[1], v[1]); end.",
         "L0102@1:161"},
        {"program p; type Pr = record a, b: Int32; end; Ar = array[Int32 range 1..3] of Int32; var v: Ar; procedure W(a: array[Int32 range <>] of Int32; var y: Int32); begin y := a[1]; end; begin W(v, v[2]); end.",
         "L0102@1:193"},
        {"program p; type Pr = record a, b: Int32; end; Ar = array[Int32 range 1..3] of Int32; var q: Pr; procedure S(var x: Pr; y: Pr); begin x := y; end; begin S(y => q, x => q); end.",
         "L0102@1:160"},
        {"program p; type Pr = record a, b: Int32; end; Ar = array[Int32 range 1..3] of Int32; var g: Pr; procedure T1(r: Pr); begin g.a := r.b; end; begin T1(g); end.",
         "L0102@1:150"},
        {"program p; type Pr = record a, b: Int32; end; Ar = array[Int32 range 1..3] of Int32; var g: Pr; procedure T1(r: Pr); begin g.a := r.b; end; procedure T2(r: Pr); begin T1(r); end; begin T2(g); end.",
         "L0102@1:189"},
        {"program p; var g: Int32; procedure T1(var r: Int32); begin g := r; end; begin T1(g); end.",
         "L0102@1:82"},
        {"program p; var g: Int32; procedure T1(var r: Int32); begin end; procedure T2(); begin T1(g); end; procedure T3(var r: Int32); begin T2(); end; begin T3(g); end.",
         "L0102@1:153"},
        {"program p; type Pr = record a, b: Int32; end; Ar = array[Int32 range 1..3] of Int32; var v: Ar; i, j: Int32; procedure W(var x, y: Int32); begin x := y; end; begin i := 1; j := 1; W(v[i], v[j]); W(v[1], v[2]); end.",
         ""},
        {"program p; type Pr = record a, b: Int32; end; Ar = array[Int32 range 1..3] of Int32; var q, w: Pr; procedure S(var x, y: Pr); begin x := y; end; begin S(q, w); end.",
         ""},
        {"program p; type Pr = record a, b: Int32; end; Ar = array[Int32 range 1..3] of Int32; var q: Pr; procedure S(var x: Int32; y: Int32); begin x := y; end; procedure S2(var x, y: Int32); begin x := y; end; begin S(q.a, q.a); S2(q.a, q.b); end.",
         ""},
        {"program p; type Pr = record a, b: Int32; end; Ar = array[Int32 range 1..3] of Int32; var q: Pr; procedure S(x, y: Pr); begin end; begin S(q, q); end.",
         ""},
        {"program p; type Pr = record a, b: Int32; end; Ar = array[Int32 range 1..3] of Int32; var g: Pr; procedure T1(r: Pr); begin writeln(g.a, r.b); end; begin T1(g); end.",
         ""},
        {"program p; type Pr = record a, b: Int32; end; Ar = array[Int32 range 1..3] of Int32; var v: Ar := {1, 2, 3}; begin move(v, 1, v, 2, 2); writeln(v[3]); end.",
         ""},
        {"program p; type Pr = record a, b: Int32; end; Ar = array[Int32 range 1..3] of Int32; procedure Q(var a, b: Ar); external \"c\"; var v: Ar; begin Q(v, v); end.",
         ""},
        {"program p; type R = record x, y: Int32; end; type A = array[Int32 range 1..2] of Int32; procedure Q(r: R); overload; begin writeln(r.x); end; procedure Q(a: A); overload; begin writeln(a[2]); end; begin Q({x: 1; y: 2}); Q({3, 4}); end.",
         ""},
        {"program p; type R = record x: Int32; end; type P1 = ^R; P2 = ^Int32; procedure Q(a: P1); overload; begin end; procedure Q(a: P2); overload; begin end; begin Q(nil); end.",
         "L0096@1:158 L0000@1:80 L0000@1:121"},
        {"program p; function F(a: Int32): Int32; overload; begin return a; end; procedure F(a: Float64); overload; begin end; begin F(Int32(1)); F(1.5); end.",
         "L0037@1:124"},
        {"program p; procedure Q(a: array[Int32 range <>] of Int32); overload; begin end; procedure Q(a: array[Int32 range 1..3] of Int32); overload; begin end; begin end.",
         "L0094@1:91 L0000@1:22"},
        {"program p; procedure Q(a: array[Int32 range <>] of Int32); overload; begin end; procedure Q(a: array[Int64 range <>] of Int32); overload; begin end; var v: array[Int64 range 1..2] of Int32; begin Q(v); end.",
         ""},
        {"program p; procedure Q(a: Int32); overload; begin end; var Q: Int32; begin end.",
         "L0023@1:60 L0000@1:22 L0101@1:22"},
        {"program p; procedure Q(a: Int32); overload; begin end; procedure Q(a: Float64); overload; begin end; begin Q(x => 1); end.",
         "L0095@1:108 L0000@1:22 L0000@1:66"},
        {"program p; procedure Q(a: Int32); overload; begin end; procedure Q(a: Float64); overload; begin end; var u: Int64 := 1; begin Q(u); end.",
         "L0095@1:127 L0000@1:22 L0000@1:66"},
        /* operators defined by a program (Luxia 1, step 2) */
        {"program p; type V = record x: Int32; end; function \"+\"(a, b: V): V; begin return {x: a.x + b.x}; end; var u: V := {x: 1}; begin u := u + u; writeln(u.x); end.",
         ""},
        {"program p; type V = record x: Int32; end; function \"and\"(a, b: V): V; begin return a; end; begin end.",
         "L0097@1:52"},
        {"program p; type V = record x: Int32; end; function \"<>\"(a, b: V): Boolean; begin return true; end; begin end.",
         "L0097@1:52"},
        {"program p; type V = record x: Int32; end; procedure \"+\"(a, b: V); begin end; begin end.",
         "L0097@1:53"},
        {"program p; type V = record x: Int32; end; function \"*\"(a: V): V; begin return a; end; begin end.",
         "L0097@1:52"},
        {"program p; type V = record x: Int32; end; function \"not\"(a, b: V): V; begin return a; end; begin end.",
         "L0097@1:52"},
        {"program p; type V = record x: Int32; end; function \"+\"(var a: V; b: V): V; begin return a; end; begin end.",
         "L0097@1:52"},
        {"program p; type V = record x: Int32; end; function \"+\"(a: V; b: V := {x: 1}): V; begin return a; end; begin end.",
         "L0097@1:52"},
        {"program p; type V = record x: Int32; end; function \"<\"(a, b: V): Int32; begin return 1; end; begin end.",
         "L0097@1:52"},
        {"program p; function \"+\"(a, b: Int32): Int32; begin return 0; end; begin end.",
         "L0098@1:21"},
        {"program p; type V = record x: Int32; end; function \"+\"(a, b: V): V; overload; begin return a; end; begin end.",
         "L0097@1:52"},
        {"program p; type V = record x: Int32; end; function \"+\"(a, b: V): V; begin return a; end; function \"+\"(a, b: V): V; begin return b; end; begin end.",
         "L0094@1:99 L0000@1:52"},
        {"program p; type M = new Int64; function \"+\"(a, b: M): M; begin return M(Int64(a) * 2); end; var mv: M := 3; begin writeln(Int64(mv + mv), \" \", 1 + 2); end.",
         ""},
        {"program p; type M = new Int64; function \"*\"(a: M; b: Float64): M; begin return a; end; var mv: M := 3; begin writeln(Int64(mv * 2)); end.",
         "L0096@1:127 L0000@1:41"},
        {"program p; type V = record x: Int32; end; function \"=\"(a, b: V): Boolean; begin return true; end; var u, w: V; begin u := {x: 1}; w := {x: 2}; writeln(u = w, u <> w); end.",
         ""},
        {"program p; type V = record x: Int32; end; begin writeln({x: 1} < {x: 2}); end.",
         "L0033@1:57 L0033@1:66"},
        {"program p; type V = record x: Int32; end; function \"-\"(a: V): V; begin return {x: -a.x}; end; var u: V := {x: 4}; begin u := -u; writeln(u.x); end.",
         ""},
        {"program p; type V = record x: Int32; end; function \"+\"(a, b: V): V; begin return a; end; var u: V := {x: 1}; begin u := u + {x: 2}; writeln(u.x); end.",
         ""},
        /* str for the types of a program (Luxia 1, step 2) */
        {"program p; type V = record x: Int32; end; function str(v: V): String; begin return \"v\"; end; begin end.",
         "L0023@1:52"},
        {"program p; type V = record x: Int32; end; procedure str(v: V); overload; begin end; begin end.",
         "L0100@1:53"},
        {"program p; type V = record x: Int32; end; function str(v: V; n: Int32): String; overload; begin return \"v\"; end; begin end.",
         "L0100@1:52"},
        {"program p; type V = record x: Int32; end; function str(var v: V): String; overload; begin return \"v\"; end; begin end.",
         "L0100@1:52"},
        {"program p; type V = record x: Int32; end; function str(v: V): Int32; overload; begin return 1; end; begin end.",
         "L0100@1:52"},
        {"program p; function str(v: Int32): String; overload; begin return \"i\"; end; begin end.",
         "L0100@1:21"},
        {"program p; type V = record x: Int32; end; function str(v: V): String; overload; begin return \"a\"; end; function str(w: V): String; overload; begin return \"b\"; end; begin end.",
         "L0094@1:113 L0000@1:52"},
        {"program p; type V = record x: Int32; end; var u: V; begin writeln(u); end.",
         "L0027@1:67"},
        {"program p; type V = record x: Int32; end; function str(v: V): String; overload; begin return \"<\" & str(v.x) & \">\"; end; var u: V := {x: 3}; begin writeln(u, str(u), u:5); end.",
         ""},
        {"program p; type V = record x: Int32; end; function str(v: V): String; overload; begin return \"v\"; end; var u: V; begin writeln(u:5:2); end.",
         "L0048@1:132"},        /* routines nested in a routine (§ 8.9) */
        /* a routine inside a nested one, a nested one of C, an operator and a str nested (L0017) */
        {"program p; procedure A(); procedure B(); procedure C(); begin end; begin end; begin end; begin A(); end.",
         "L0017@1:52"},
        {"program p; procedure A(); procedure B(); external \"c\"; begin end; begin A(); end.",
         "L0017@1:37"},
        {"program p; procedure A(); function \"+\"(a, b: Boolean): Boolean; begin return a or b; end; begin end; begin A(); end.",
         "L0017@1:36"},
        {"program p; type V = record a: Int32; end; procedure A(); function str(v: V): String; overload; begin return \"v\"; end; begin end; begin A(); end.",
         "L0017@1:67"},
        /* what a nested routine sees: the variables declared before it, not those of the body; it is not seen outside */
        {"program p; procedure A(); var x: Int32 := 1; procedure B(); begin writeln(x, y); end; var y: Int32 := 2; begin B(); end; begin A(); end.",
         "L0024@1:78 L0000@1:91"},
        {"program p; procedure A(); procedure B(); begin writeln(z); end; begin var z: Int32 := 1; B(); end; begin A(); end.",
         "L0021@1:56"},
        {"program p; procedure A(); procedure B(); begin end; begin end; begin B(); end.",
         "L0021@1:70"},
        {"program p; procedure A(); var Q: Int32; procedure Q(); begin end; begin end; begin A(); end.",
         "L0023@1:51 L0000@1:31"},
        /* a parameter without a mode stays constant; exit acts inside the nested routine */
        {"program p; procedure A(n: Int32); procedure B(); begin n := 2; end; begin B(); end; begin A(1); end.",
         "L0034@1:56"},
        {"program p; procedure A(); var i: Int32 := 0; procedure B(); begin exit; end; begin while i < 3 do B(); i := i + 1; end; end; begin A(); end.",
         "L0045@1:67"},
        /* overloading among nested routines and with a name of the file (§ 5.4, § 8.8) */
        {"program p; procedure A(); procedure Lone(); overload; begin end; begin Lone(); end; begin A(); end.",
         "L0101@1:37"},
        {"program p; procedure A(); procedure M(a: Int32); begin end; procedure M(a: Float64); begin end; begin end; begin A(); end.",
         "L0093@1:71 L0000@1:37"},
        {"program p; function Max(a, b: Int32): Int32; overload; begin if a > b then return a; end; return b; end; procedure A(); function Max(a, b: Float64): Float64; begin if a > b then return a; end; return b; end; begin writeln(Max(Int32(1), 2)); end; begin A(); end.",
         "L0101@1:21 L0027@1:227"},
        {"program p; function Max(a, b: Int32): Int32; begin if a > b then return a; end; return b; end; procedure A(); function Max(a, b: Float64): Float64; overload; begin if a > b then return a; end; return b; end; begin writeln(Max(1.5, 0.5)); end; begin A(); end.",
         "L0101@1:120"},
        {"program p; function Max(a, b: Int32): Int32; overload; begin if a > b then return a; end; return b; end; procedure A(); function Max(a, b: Float64): Float64; overload; begin if a > b then return a; end; return b; end; begin writeln(Max(1.5, 0.5)); end; begin A(); end.",
         ""},
        /* a variable of the routine given by address to a nested routine that can change it (§ 8.1) */
        {"program p; type Row = record a, b: Int32; end; procedure A(); var rows: Row; procedure Fix(r: Row); begin rows.a := r.b; end; begin rows := {a: 1; b: 2}; Fix(rows); end; begin A(); end.",
         "L0102@1:159"},
        {"program p; procedure A(); var x: Int32 := 0; procedure W(var r: Int32); begin x := r; end; begin W(x); end; begin A(); end.",
         "L0102@1:100"},
        {"program p; procedure A(); var x: Int32 := 0; procedure S(); begin x := 1; end; procedure W(var r: Int32); begin S(); end; begin W(x); end; begin A(); end.",
         "L0102@1:131"},
        {"program p; type Row = record a, b: Int32; end; procedure A(); var rows: Row; procedure Show(r: Row); begin writeln(r.a); end; begin rows := {a: 1; b: 2}; Show(rows); end; begin A(); end.",
         ""},
        /* procedural types (§ 3.15): the profile (modes, types with their ranges, result), types by name and conversions, two names compared, the forms of the type */
        {"program p; type TC = function(a: Int32): Boolean; function L(x: Int64): Boolean; begin return x < 0; end; var c: TC := L; begin end.",
         "L0105@1:120"},
        {"program p; type TC = function(a: Int32): Boolean; function L(var x: Int32): Boolean; begin return x < 0; end; var c: TC := L; begin end.",
         "L0105@1:124"},
        {"program p; type TC = function(a: Int32): Boolean; type S = Int32 range 1..9; function L(x: S): Boolean; begin return x < 3; end; var c: TC := L; begin end.",
         "L0105@1:143"},
        {"program p; type TC = function(a: Int32): Boolean; function L(x: Int32): Int32; begin return x; end; var c: TC := L; begin end.",
         "L0105@1:114"},
        {"program p; type TC = procedure(a: Int32); function L(x: Int32): Int32; begin return x; end; var c: TC := L; begin end.",
         "L0105@1:106"},
        {"program p; type TC = function(a: Int32): Boolean; TD = function(a: Int32): Boolean; function L(x: Int32): Boolean; begin return x > 0; end; var c: TC := L; d: TD; begin d := c; end.",
         "L0027@1:175"},
        {"program p; type TC = function(a: Int32): Boolean; TE = function(a: Int64): Boolean; var c: TC; e: TE; begin e := TE(c); end.",
         "L0105@1:114"},
        {"program p; function L(x: Int32): Boolean; begin return x > 0; end; function M(x: Int32): Boolean; begin return x > 0; end; begin writeln(L = M); end.",
         "L0103@1:140"},
        {"program p; type TC = function(a: Int32): Boolean; function L(x: Int32): Boolean; begin return x > 0; end; var c: TC := L; begin writeln(c < c); end.",
         "L0028@1:139"},
        {"program p; procedure Q(f: procedure(a: Int32)); begin end; begin end.",
         "L0106@1:27"},
        {"program p; type TR = record f: function(): Int32; end; begin end.",
         "L0106@1:32"},
        {"program p; type TC = function(a: Int32 := 1): Boolean; begin end.",
         "L0106@1:43"},
        {"program p; function L(x: Int32): Boolean; begin return x > 0; end; var c := L; begin end.",
         "L0103@1:77"},
        {"program p; function L(x: Int32): Boolean; begin return x > 0; end; var i: Int32; begin i := L; end.",
         "L0103@1:93"},
        {"program p; type TC = procedure(a: Int32); procedure A(); procedure N(a: Int32); begin end; var c: TC := N; begin end; begin A(); end.",
         "L0104@1:105"},
        {"program p; type TC = procedure(a: Int32); procedure X(a: Int32); external \"c\" name \"abs\"; var c: TC := X; begin end.",
         "L0104@1:104"},
        {"program p; type TC = procedure(); var c: TC := writeln; begin end.",
         "L0104@1:48"},
        {"program p; type TF = function(v: Int32): String; var f: TF := str; begin end.",
         "L0104@1:63"},
        {"program p; type TC = procedure(a, b: Int32); procedure P2(a, b: Int32); begin writeln(a - b); end; var c: TC := P2; begin c(b => 1, a => 2); end.",
         "L0090@1:125 L0090@1:133"},
        {"program p; type TC = procedure(a, b: Int32); procedure P2(a, b: Int32); begin writeln(a - b); end; var c: TC := P2; begin c(1); end.",
         "L0035@1:123"},
        {"program p; type TC = function(a: Int32): Int32; function F(a: Int32): Int32; begin return a; end; var c: TC := F; begin c(1); end.",
         "L0037@1:121"},
        {"program p; type TC = procedure(a: Int32); procedure Q(a: Int32); external \"c\" name \"abs\"; procedure R(c: TC); external \"c\" name \"x\"; begin end.",
         "L0060@1:106"},
        {"program p; type TC = procedure(a: Int32); var c: TC; begin writeln(c); end.",
         "L0027@1:68"},
        {"program p; type TC = function(a, b: Int32): Boolean; TD = function(a, b: Float64): Boolean; function Less(a, b: Int32): Boolean; overload; begin return a < b; end; function Less(a, b: Float64): Boolean; overload; begin return a > b; end; procedure Sort(c: TC); overload; begin writeln(\"int \", c(1, 2)); end; procedure Sort(d: TD); overload; begin writeln(\"float \", d(1.0, 2.0)); end; begin Sort(Less); end.",
         "L0096@1:391 L0000@1:249 L0000@1:319"},
        {"program p; type TC = function(a, b: Int32): Boolean; function Less(a, b: Int32): Boolean; begin return a < b; end; procedure A(); function Less(a, b: Int32): Boolean; begin return a > b; end; procedure Sort(c: TC); begin end; begin Sort(Less); end; begin A(); end.",
         "L0104@1:238"},
        {"program p; type TC = function(a: Int32): Int32; function F(a: Int32): Int32; begin return a + 1; end; const K: TC = F; var a: array[Int32 range 1..K] of Int32; begin end.",
         "L0027@1:148"},
        {"program p; type TC = function(): TC; begin end.",
         "L0047@1:17"},
        /* no routine of the name with the profile; one object given twice through a value; a call of what is neither a routine nor a value */
        {"program p; type TC = function(a: Int32): Boolean; function L(x: Int64): Boolean; overload; begin return x < 0; end; function L(x: Float64): Boolean; overload; begin return x < 0.0; end; var c: TC := L; begin end.",
         "L0105@1:200"},
        {"program p; type TC = procedure(var a, b: Int32); procedure S(var a, b: Int32); begin a := b; end; var c: TC := S; x: Int32 := 1; begin c(x, x); end.",
         "L0102@1:141"},
        /* a variable of the file given by address to a value whose routines can write it (§ 8.1, § 11.5) */
        {"program p; type TW = procedure(var r: Int32); var g: Int32 := 0; procedure W(var r: Int32); begin g := r; end; var c: TW := W; begin c(g); end.",
         "L0102@1:136"},
        {"program p; type TW = procedure(var r: Int32); var g: Int32 := 0; h: Int32 := 0; procedure W(var r: Int32); begin h := r; end; var c: TW := W; begin c(g); end.",
         ""},
        {"program p; var x: Int32 := 1; begin x(1); end.",
         "L0036@1:37"},
        /* exceptions (§ 3.16, § 7.9): declarations, branches, raise;,
           finally, no_handlers, the occurrence, the grammar */
        {"program p;\n"
         "procedure Parse();\n"
         "type Bad = exception;\n"
         "begin\n"
         "end;\n"
         "begin\n"
         "  Parse();\n"
         "end.\n",
         "L0107@3:6"},
        {"program p;\n"
         "type E = exception;\n"
         "var x: E;\n"
         "begin\n"
         "end.\n",
         "L0107@3:8"},
        {"program p;\n"
         "type A = exception(Int32);\n"
         "begin\n"
         "end.\n",
         "L0107@2:20"},
        {"program p;\n"
         "type A = exception(B);\n"
         "  B = exception(A);\n"
         "begin\n"
         "  raise A;\n"
         "end.\n",
         "L0107@3:17"},
        {"program p;\n"
         "begin\n"
         "  try\n"
         "    writeln(1);\n"
         "  except\n"
         "    when ConstraintError:\n"
         "      writeln(\"constraint\");\n"
         "    when DivisionError:\n"
         "      writeln(\"division\");\n"
         "  end;\n"
         "end.\n",
         "L0108@8:10"},
        {"program p;\n"
         "begin\n"
         "  try\n"
         "    writeln(1);\n"
         "  except\n"
         "    when IndexError, IndexError:\n"
         "      writeln(2);\n"
         "    when ConstraintError, RangeError:\n"
         "      writeln(3);\n"
         "    when StorageError:\n"
         "      writeln(4);\n"
         "    when var e:\n"
         "      writeln(5);\n"
         "    else\n"
         "      writeln(6);\n"
         "  end;\n"
         "end.\n",
         "L0108@6:22 L0108@8:27 L0108@10:10 L0108@12:5"},
        {"program p;\n"
         "type S = exception(StorageError);\n"
         "begin\n"
         "end.\n",
         "L0108@2:20"},
        {"program p;\n"
         "begin\n"
         "  raise;\n"
         "end.\n",
         "L0109@3:3"},
        {"program p;\n"
         "function F(): Int32;\n"
         "begin\n"
         "  try\n"
         "    return 1;\n"
         "  finally\n"
         "    return 2;\n"
         "  end;\n"
         "end;\n"
         "begin\n"
         "  writeln(F());\n"
         "end.\n",
         "L0110@7:5"},
        {"program p;\n"
         "begin\n"
         "  loop\n"
         "    try\n"
         "      writeln(1);\n"
         "    finally\n"
         "      exit;\n"
         "    end;\n"
         "  end;\n"
         "  try\n"
         "  finally\n"
         "    for var i: Int32 := 1 to 2 do\n"
         "      exit;\n"
         "    end;\n"
         "  end;\n"
         "end.\n",
         "L0110@7:7"},
        {"program p;\n"
         "pragma restrictions(no_handlers);\n"
         "begin\n"
         "  try\n"
         "    writeln(1);\n"
         "  finally\n"
         "    writeln(2);\n"
         "  end;\n"
         "end.\n",
         "L0111@4:3"},
        {"program p;\n"
         "procedure Q(var s: String);\n"
         "begin\n"
         "end;\n"
         "begin\n"
         "  try\n"
         "    writeln(1);\n"
         "  except\n"
         "    when DivisionError var e:\n"
         "      writeln(e.code);\n"
         "      writeln(e);\n"
         "      e.message := \"x\";\n"
         "      Q(e.message);\n"
         "  end;\n"
         "end.\n",
         "L0112@10:16 L0112@11:15 L0112@12:7 L0112@13:9"},
        {"program p;\n"
         "begin\n"
         "  raise Int32;\n"
         "  raise RangeError with 5;\n"
         "end.\n",
         "L0027@3:9 L0027@4:25"},
        {"program p;\n"
         "begin\n"
         "  try\n"
         "    writeln(1);\n"
         "  end;\n"
         "  try\n"
         "    writeln(1);\n"
         "  except\n"
         "  end;\n"
         "end.\n",
         "L0010@4:16 L0010@8:9"},
};

static void check_string(const char *src, char **errors)
{
    limba_source s;
    limba_source_init(&s);
    uint32_t f = limba_source_add(&s, "t.luxia", src, strlen(src));
    limba_report rep;
    limba_report_init(&rep, &s, 'L', 0);
    limba_lx lx;
    limba_lx_init(&lx);
    limba_lx_run(&lx, &s, f, &rep);
    limba_lx_ast t;
    limba_lx_ast_init(&t);
    limba_lx_parse(&t, &lx, &s, &rep);
    if (rep.errors == 0) {
        limba_lxs sema;
        limba_lxs_init(&sema, &t, &lx, &s, &rep);
        limba_lxs_check(&sema);
        limba_lxs_free(&sema);
    }
    size_t n;
    FILE *out = open_memstream(errors, &n);
    for (uint32_t i = 0; i < rep.count; i++) {
        limba_where w;
        if (!limba_source_where(&s, rep.item[i].loc, &w))
            w.line = w.col = 0;
        fprintf(out, "%sL%04u@%u:%u", i ? " " : "", rep.item[i].code, w.line,
                w.col);
    }
    fclose(out);
    if (getenv("LIMBA_TEST_VERBOSE"))
        limba_report_print(&rep, stderr);
    limba_lx_ast_free(&t);
    limba_lx_free(&lx);
    limba_report_free(&rep);
    limba_source_free(&s);
}

/* programs compiled to the IR and run by the reference interpreter:
   what they print, and how they end: "ok", "trap N", "halt N", or the
   compile errors as "errors L0053@1:54" */
typedef struct {
    const char *src;
    const char *out;
    const char *end;
} run_case;

static const run_case
    run_cases[] =
        {
            {"program p; begin writeln(\"ciao, \", 42, ' ', true); end.",
             "ciao, 42 true\n", "ok"},
            /* constant strings joined, two empty ones too */
            {"program p; const e = \"\" & \"\"; f = e & 'a' & \"\"; "
             "begin writeln(length(e), f); end.",
             "0a\n", "ok"},
            /* integers: div truncates, mod has the sign of the divisor, rem of
               the dividend */
            {"program p;\nvar a, b, c: Int32;\nbegin\n  a := -7; b := 2; c := -2;\n"
             "  writeln(a div b, \" \", a mod b, \" \", a rem b);\n  a := 7;\n"
             "  writeln(a div c, \" \", a mod c, \" \", a rem c);\nend.",
             "-3 1 -1\n-3 -1 1\n", "ok"},
            {"program p; var a: Int8 := 100; begin a := a + a; writeln(a); end.",
             "", "trap 6"},
            {"program p; var u: UInt32 := 0; begin u := u - 1; end.", "",
             "trap 6"},
            {"program p; var u: UInt8 := 16; begin u := u * u; end.", "",
             "trap 6"},
            {"program p; var b: Bits8 := 250;\nbegin\n  b := b + 10; writeln(b);\n"
             "  b := not b; writeln(b);\n  b := b shl 1; writeln(b);\nend.",
             "4\n251\n246\n", "ok"},
            {"program p; var b: Bits8 := 1; n: Int32 := 8; begin b := b shl n; "
             "end.",
             "", "trap 104"},
            {"program p; type Vec = array[Int32 range 1..3] of Int32; var v: Vec; i: "
             "Int32 := 4; begin v[i] := 1; end.",
             "", "trap 100 at 1:91"},
            {"program p; type P = Int32 range 0..100; var x: P; y: Int32 := 101; "
             "begin x := y; end.",
             "", "trap 101"},
            {"program p; type N = record a: Int32; end; var p: ^N; begin p.a := 1; "
             "end.",
             "", "trap 102"},
            {"program p; var a: Int32 := 1; z: Int32 := 0; begin writeln(a div z); "
             "end.",
             "", "trap 11 at 1:62"},
            {"program p; function f(x: Int32): Int32; begin return 10 div x; end; "
             "begin writeln(f(0)); end.",
             "", "trap 11 at 1:57"},
            {"program p; var a: Int64 := -9223372036854775807 - 1; m: Int64 := -1; "
             "begin writeln(a div m); end.",
             "", "trap 6"},
            {"program p; var f: Float64 := 2.5;\nbegin\n  writeln(Int32(f), \" \", "
             "Int32(-f), \" \", Int32(2.5));\n  f := 3.0e10; writeln(Int32(f));\n"
             "end.",
             "3 -3 3\n", "trap 103"},
            /* loops */
            {"program p;\nvar s: Int64 := 0;\nbegin\n"
             "  for var i: Int8 := 120 to 127 do s := s + Int64(i); end;\n"
             "  writeln(s);\n"
             "  for var i: Int32 := 5 downto 1 do write(i); end;\n  writeln();\n"
             "  for var i: Int32 := 3 to 1 do writeln(\"never\"); end;\nend.",
             "988\n54321\n", "ok"},
            {"program p;\nvar i: Int32 := 0; n: Int32 := 0;\nbegin\n"
             "  while i < 10 do\n    i := i + 1;\n    continue when i mod 2 = 0;\n"
             "    n := n + i;\n  end;\n  writeln(n);\n"
             "  repeat i := i - 3; until i < 0;\n  writeln(i);\n"
             "  loop i := i + 1; exit when i = 5; end;\n  writeln(i);\nend.",
             "25\n-2\n5\n", "ok"},
            {"program p;\ntype Col = (A, B, D);\nvar c: Col := B; k: Int32 := 7;\nbegin\n"
             "  case c of when A: writeln(\"a\"); when B, D: writeln(\"bd\"); end;\n"
             "  case k of when 1..5: writeln(\"low\"); when 6..9: writeln(\"mid\"); "
             "else writeln(\"high\"); end;\n"
             "  k := 42;\n"
             "  case k of when 1..5: writeln(\"low\"); else writeln(\"high\"); end;\n"
             "end.",
             "bd\nmid\nhigh\n", "ok"},
            /* strings and output */
            {"program p;\nvar s: String := \"ciao\";\nbegin\n"
             "  s := s & ' ' & \"mondo\";\n"
             "  writeln(s, \" \", length(s), \" \", s[1], \" \", copy(s, 6, 5));\n"
             "  writeln(s = \"ciao mondo\", \" \", \"a\" < \"b\");\n"
             "  writeln(chr(65), ord('a'), str(12) & \"!\");\nend.",
             "ciao mondo 10 99 mondo\ntrue true\nA9712!\n", "ok"},
            {"program p; begin writeln(3.14159:0:2, \"|\", 42:5, \"|\", \"ab\":4, "
             "\"|\", 1.5:8:3); end.",
             "3.14|   42|  ab|   1.500\n", "ok"},
            {"program p; var f: Float32 := 0.1; begin writeln(Float64(f):0:10); "
             "end.",
             "0.1000000015\n", "ok"},
            /* and then: no nil reached */
            {"program p; type N = record a: Int32; end; var p: ^N := nil; begin if "
             "p <> nil and p.a = 1 then writeln(\"no\"); else writeln(\"safe\"); "
             "end; end.",
             "safe\n", "ok"},
            /* records, arrays, parameters */
            {"program p;\ntype\n  Pt = record x, y: Int32; end;\n"
             "  Vec = array[Int32 range 0..4] of Int32;\nvar v: Vec; q: Pt;\n"
             "procedure Fill(var a: array[Int32 range <>] of Int32);\nbegin\n"
             "  for var i := low(a) to high(a) do a[i] := Int32(i) * 10; end;\n"
             "end;\n"
             "function Sum(a: array[Int32 range <>] of Int32): Int64;\nvar s: Int64 := "
             "0;\nbegin\n"
             "  for var i := 0 to high(a) do s := s + Int64(a[i]); end;\n"
             "  return s;\nend;\n"
             "procedure Shift(var p: Pt; dx: Int32);\nbegin p.x := p.x + dx; end;\n"
             "begin\n  Fill(v);\n  writeln(Sum(v), \" \", v[4]);\n"
             "  q.x := 1; q.y := 2;\n  Shift(q, 5);\n  var r: Pt := q;\n  r.y := 9;\n"
             "  writeln(q.x, \" \", q.y, \" \", r.x, \" \", r.y);\nend.",
             "100 40\n6 2 6 9\n", "ok"},
            {"program p;\ntype PN = ^Node; Node = record v: Int32; next: PN; end;\n"
             "var head: PN := nil; n: Int32 := 0;\nbegin\n"
             "  for var i: Int32 := 1 to 5 do\n    var c := new(Node);\n"
             "    c.v := i; c.next := head; head := c;\n  end;\n"
             "  var p := head;\n  while p <> nil do\n    n := n + p.v;\n"
             "    var q := p.next;\n    dispose(p);\n    p := q;\n  end;\n"
             "  writeln(n);\nend.",
             "15\n", "ok"},
            {"program p;\nbegin\n  var n: Int32 := 4;\n"
             "  var a: array[Int32 range 1..n] of Int64;\n"
             "  for var i := 1 to n do a[i] := Int64(i) * Int64(i); end;\n"
             "  writeln(a[4], \" \", length(a), \" \", low(a), \" \", high(a));\n"
             "end.",
             "16 4 1 4\n", "ok"},
            {"program p;\nvar n: Int32 := 5;\nprocedure Get(out r: Int32);\nbegin r := "
             "7; end;\nbegin\n  if not val(\"123\", n) then writeln(\"bad\"); end;\n"
             "  writeln(n);\n  if val(\"x1\", n) then writeln(\"?\"); end;\n"
             "  writeln(n);\n  var z: Int32;\n  Get(z);\n  writeln(z);\nend.",
             "123\n123\n7\n", "ok"},
            {"program p;\nfunction Fib(n: Int32): Int32;\nbegin\n  if n < 2 then "
             "return n; end;\n  return Fib(n - 1) + Fib(n - 2);\nend;\nbegin "
             "writeln(Fib(20)); end.",
             "6765\n", "ok"},
            {"program p; var b: Int64 := 3; begin writeln(b ** 4, \" \", 2.0 ** 10); "
             "end.",
             "81 1024.0\n", "ok"},
            /* ** with a real exponent: a constant gives the bits of the
               run time (§ 6.3), an integer exponent between constants is
               exact (§ 4.2); Float32 through Float64, rounded once */
            {"program p; const C: Float64 = Float64(1.1) ** 2.0; D: Float32 = "
             "Float32(1.1) ** Float32(2.5); R: Float64 = 2.0 ** 0.5;\nvar x: "
             "Float64 := 1.1; y: Float32 := 1.1; e: Float64 := 2.0; f: Float32 "
             ":= 2.5;\nbegin writeln(C, \" \", x ** 2.0, \" \", x ** e, \" \", "
             "C = x ** e); writeln(D, \" \", y ** 2.5, \" \", D = y ** f); "
             "writeln(Float64(1.1) ** 2, \" \", x ** 2, \" \", R); end p.",
             "1.2100000000000002 1.2100000000000002 1.2100000000000002 true\n"
             "1.2690588 1.2690588 true\n1.21 1.2100000000000002 "
             "1.4142135623730951\n",
             "ok"},
            /* no error at run time: nan, inf; a constant without a type
               takes the type of the other operand */
            {"program p; var m: Float64 := -8.0; z: Float64 := 0.0; h: Float64 "
             ":= 0.5;\nbegin writeln(m ** (1.0 / 3.0), \" \", z ** (-1.0), \" \", "
             "z ** 0.0, \" \", m ** 3.0, \" \", 4.0 ** h, \" \", 2 ** h); end p.",
             "nan inf 1.0 -512.0 2.0 1.4142135623730951\n", "ok"},
            {"program p; begin writeln(\"a\"); halt(3); writeln(\"b\"); end.",
             "a\n", "halt 3"},
            /* a range is checked at the assignment, the argument, the return,
               whatever the value computed last */
            {"program p;\ntype R = Int16 range 0..10;\nvar x: R := 3; y: Int16 := "
             "10;\nbegin\n  x := (y + 1);\nend p.",
             "", "trap 101 at 5:3"},
            {"program p;\ntype R = Int16 range 0..10;\nvar y: Int16 := 10;\nprocedure "
             "Q(a: R);\nbegin\nend Q;\nbegin\n  Q((y + 1));\nend p.",
             "", "trap 101 at 8:3"},
            {"program p;\ntype R = Int16 range 0..10;\nvar x: R := 10;\nfunction "
             "F(a: R): R;\nbegin\n  return (a + 1);\nend F;\nbegin\n  "
             "writeln(F(x));\nend p.",
             "", "trap 101 at 6:3"},
            /* inside an operation a constant takes the base type of a range */
            {"program p; type R = Int16 range -5..20; var x: R := 3; y: Int16 := 0; "
             "begin y := x + 100; writeln(y, \" \", x < 100); end p.",
             "103 true\n", "ok"},
            /* in on constants is a constant (it made an iconst without a type)
             */
            {"program p; type R = Int8 range 1..5; var b: Boolean := false; begin b "
             ":= 0 in 0..10; writeln(b, \" \", 5 in 1..3, \" \", 3 in R, \" \", 9 in "
             "R); end p.",
             "true false true false\n", "ok"},
            /* a value without a sign never fits a range below zero */
            {"program p; type R = Int32 range -1..-1; var b: Bits16 := 5; begin "
             "writeln(R(b)); end p.",
             "", "trap 103"},
            /* empty ranges, as in Ada: no element, every index outside */
            {"program p; type E = Int32 range 1..0; A = array[E] of Int32; var f: A; "
             "begin writeln(length(f), \" \", low(f), \" \", high(f)); end p.",
             "0 1 0\n", "ok"},
            {"program p; var n: Int32 := 0; begin var d: array[Int32 range 1..n] of "
             "Int32; writeln(length(d)); for var i := low(d) to high(d) do "
             "writeln(i); end; writeln(d[1]); end p.",
             "0\n", "trap 100"},
            {"program p; type Z = Int8 range 5..1; var y: Int8 := 3; begin var z: Z "
             ":= y; end p.",
             "", "trap 101"},
            /* halt with a computed 1 is an error at run time, status 1 */
            {"program p; var n: Int32 := 1; begin halt(n); end p.", "",
             "trap 101"},
            {"program p; var n: Int32 := 0; begin halt(n); end p.", "",
             "halt 0"},
            /* val reads a literal of Luxia of the type of its variable, spaces
               around; the variable changes only when it is true */
            {"program p; var i: Int8 := 0; u: UInt64 := 0; b: Bits8 := 0; f: "
             "Float32 := 0.0; d: Float64 := 0.0; begin\n"
             "writeln(val(\" -128 \", i), \" \", i, \" \", val(\"-129\", i), \" \", i, "
             "\" \", val(\"0x7f\", i), \" \", i);\n"
             "writeln(val(\"18446744073709551615\", u), \" \", u, \" \", val(\"-0\", "
             "u), \" \", u, \" \", val(\"-1\", u), \" \", u);\n"
             "writeln(val(\"255\", b), \" \", b, \" \", val(\"256\", b), \" \", b, \" "
             "\", val(\"1_0\", b), \" \", b, \" \", val(\"1__0\", b), \" \", "
             "val(\"_1\", b), \" \", val(\"1.\", d), \" \", val(\".5\", d));\n"
             "writeln(val(\"1.0000000596046447753906250001\", f), \" \", f, \" \", "
             "val(\"3.5e38\", f), \" \", val(\"1e3\", i), \" \", val(\"1e3\", d), "
             "\" \", d);\n"
             "writeln(val(\"inf\", d), \" \", d, \" \", val(\"-inf\", d), \" \", d, "
             "\" \", val(\"nan\", d), \" \", d, \" \", val(\"-nan\", d), \" \", "
             "val(\"1e400\", d), \" \", val(\"0b101\", d), \" \", d);\nend p.",
             "true -128 false -128 true 127\n"
             "true 18446744073709551615 true 0 false 0\n"
             "true 255 false 255 true 10 false false false false\n"
             "true 1.0000001 false false true 1000.0\n"
             "true inf true -inf true nan false false true 5.0\n",
             "ok"},
            /* low(T), high(T): the first and last value of a discrete type, a
               constant of it */
            {"program p; type C = (r, g, b); S = Int8 range -3..5; var m: Int64 := "
             "low(Int64); begin writeln(low(Int8), \" \", high(UInt64), \" \", "
             "low(S), \" \", high(S), \" \", ord(high(C)), \" \", high(Boolean), "
             "\" \", ord(high(Char)));\nwriteln(m div (-1)); end p.",
             "-128 18446744073709551615 -3 5 2 true 1114111\n",
             "trap 6 at 2:11"},
            /* arg from 1 to argcount(); a width from 0, decimals from 0 to 100,
               checked where they are written */
            {"program p; begin writeln(argcount());\nwriteln(arg(1)); end p.",
             "0\n", "trap 101 at 2:9"},
            {"program p; var n: Int32 := -1; r: Float64 := 1.5; begin "
             "writeln(r:4:1, r:0);\nwriteln(r:n); end p.",
             " 1.51.5\n", "trap 101 at 2:11"},
            {"program p; var k: Int32 := 101; r: Float64 := 1.5; begin "
             "writeln(r:1:0);\nwriteln(r:3:k); end p.",
             "2\n", "trap 101 at 2:13"},
            /* an open array takes the bounds of its argument (Ada) */
            {"program p; type V = array[Int32 range <>] of Int64; var a: "
             "array[Int32 range 5..9] of Int64; n: Int32 := 3; procedure F(var v: "
             "V); begin writeln(low(v), \" \", high(v), \" \", length(v)); for var "
             "i := low(v) to high(v) do v[i] := Int64(i); end; end F; function "
             "S(v: V): Int64; var s: Int64 := 0; begin for var i := low(v) to "
             "high(v) do s := s + v[i]; end; return s; end S; begin F(a); "
             "writeln(S(a)); var d: array[Int32 range -2..n] of Int64; F(d); "
             "writeln(S(d)); var e: array[Int32 range 4..n] of Int64; F(e); "
             "writeln(S(e), \" \", a[5]); end p.",
             "5 9 5\n35\n-2 3 6\n3\n4 3 0\n0 5\n", "ok"},
            {"program p; type Small = Int32 range 1..10; var n: Int32 := 3; "
             "procedure Only(v: array[Small range <>] of Int8); begin "
             "writeln(low(v)); end Only; begin var e: array[Int32 range 4..n] of "
             "Int8; Only(e); var d: array[Int32 range 0..n] of Int8; Only(d); end "
             "p.",
             "4\n", "trap 101"},
            {"program p; var a: array[Int32 range 0..20] of Int8; procedure Q(v: "
             "array[Int32 range <>] of Int8); begin writeln(v[25]); end Q; begin "
             "Q(a); end p.",
             "", "trap 100"},
            /* no value with a sign fits a range above INT64_MAX */
            {"program p; type R = UInt64 range "
             "18446744073709551610..18446744073709551611; var x: Int8 := 1; begin "
             "writeln(R(x)); end p.",
             "", "trap 103"},
            /* constants are computed exactly, past 64 bits, and checked when
               they take a type */
            {"program p; const k1 = 2 ** 70 div 2 ** 60; k2 = (-7) mod 3; k3 = "
             "(-7) rem 3; k4 = abs (-(2 ** 90)) div (2 ** 89); k5: Int16 = k1 * 3; "
             "k6 = 18446744073709551616 * 4; var x: Int8 := 1; begin const k7 = k6 "
             "mod 97; writeln(k1, \" \", k2, \" \", k3, \" \", k4, \" \", k5, \" \", x "
             "+ k7, \" \", (k6 * k6) mod 100 + x); end p.",
             "1024 2 -1 2 3072 51 97\n", "ok"},
            /* nil is reported where it is gone through: the . or the ^ */
            {"program t; type R = record a: Int32; end; Ptr = ^R; var q: Ptr := "
             "nil; begin\n  writeln(q.a);\nend t.",
             "", "trap 102 at 2:12"},
            {"program t; type R = record a: Int32; end; Ptr = ^R; var q: Ptr := "
             "nil; begin\n  var r := q^;\n  writeln(r.a);\nend t.",
             "", "trap 102 at 2:13"},
            /* a dangling pointer is checked at the access itself, after all the
               statement evaluates; a second dispose is an error (§ 3.10, § 9.7)
             */
            {"program t; type R = record a: Int32; end; var q: ^R; begin q := "
             "new(R); dispose(q);\n  writeln(q.a);\nend t.",
             "", "trap 105 at 2:12"},
            {"program t; type R = record a: Int32; end; var q: ^R; function g(): "
             "Int32; begin dispose(q); return 7; end g; begin q := new(R);\n  q.a "
             ":= g();\nend t.",
             "", "trap 105 at 2:3"},
            {"program t; type R = record a: Int32; end; var q: ^R; w: R; function "
             "h(): R; begin dispose(q); return w; end h; begin q := new(R);\n  q^ "
             ":= h();\nend t.",
             "", "trap 105 at 2:3"},
            {"program t; type S = record s: String; end; var q: ^S; begin q := "
             "new(S); q.s := \"x\"; dispose(q);\n  q.s := \"y\";\nend t.",
             "", "trap 105 at 2:3"},
            {"program t; type R = record a: Int32; end; var q: ^R; begin q := "
             "new(R); dispose(q);\n  dispose(q);\nend t.",
             "", "trap 106 at 2:3"},
            {"program t; type R = record a: Int32; end; var q, w: ^R; begin q := "
             "nil; dispose(q); q := new(R); w := q; dispose(q); q := new(R); "
             "writeln(w = q, \" \", w = nil); dispose(q); end t.",
             "false false\n", "ok"},
            /* a record reached through a pointer is no argument (§ 3.10): pass
               a copy made in a variable */
            {"program t; type R = record a: Int32; end; var q: ^R; procedure "
             "show(x: R); begin dispose(q); writeln(x.a); end show; begin q := "
             "new(R); q.a := 5; var c := q^; show(c); end t.",
             "5\n", "ok"},
            {"program t; type R = record a: Int32; end; var q: ^R; procedure k(out "
             "x: Int32); begin x := 2; end k; begin q := new(R); k(q.a); "
             "writeln(q.a); dispose(q); end t.",
             "2\n", "ok"},
            {"program t; type R = record a: Int32; end; var q: ^R; procedure k(out "
             "x: Int32); begin dispose(q); x := 2; end k; begin q := new(R);\n  "
             "k(q.a);\nend t.",
             "", "trap 105 at 2:3"},
            /* the check off: no trap 105; the read is undefined (§ 10.3), and
               lir_run calls a read of freed memory a wrong module (Limba
               fe092ed) */
            {"program t; pragma suppress(dangling_check); type R = record a: Int32; "
             "end; var q: ^R; begin q := new(R); q.a := 3; dispose(q); writeln(q.a); "
             "end t.",
             "", "status 5"},
            /* arrays made by new: a vector that grows with move, Strings,
               overlapping moves, bounds, an empty one (§ 3.10, § 9.5, § 9.7) */
            {"program t;\ntype Items = array[Int64 range <>] of Int64; ItemsRef = "
             "^Items; Words = array[Int32 range <>] of String;\nprocedure Push(var "
             "v: ItemsRef; var n: Int64; x: Int64);\nbegin\n  if n = length(v^) "
             "then\n    var bigger := new(Items range 0..2 * length(v^) - 1);\n "
             "   move(v^, 0, bigger^, 0, n);\n    dispose(v);\n    v := "
             "bigger;\n  end;\n  v[n] := x;\n  n := n + 1;\nend Push;\nbegin\n  "
             "var v := new(Items range 0..1);\n  var n: Int64 := 0;\n  for var "
             "i: Int64 := 1 to 20 do Push(v, n, i * i); end;\n  writeln(n, \" \", "
             "low(v^), \" \", high(v^), \" \", length(v^), \" \", v[19]);\n  "
             "move(v^, 0, v^, 1, 5);\n  writeln(v[0], \" \", v[1], \" \", v[2], "
             "\" \", v[5]);\n  move(v^, 3, v^, 0, 4);\n  writeln(v[0], \" \", "
             "v[3]);\n  dispose(v);\n  var w := new(Words range 5..7);\n  w[5] := "
             "\"a\" & str(1);\n  w[6] := w[5] & \"b\";\n  var u := new(Words "
             "range 1..3);\n  move(w^, 5, u^, 1, 3);\n  writeln(u[1], \" \", "
             "u[2], \" [\", u[3], \"]\");\n  dispose(w);\n  writeln(u[2]);\n  "
             "dispose(u);\n  var e := new(Items range 1..0);\n  "
             "writeln(length(e^));\n  dispose(e);\nend t.",
             "20 0 31 32 400\n1 1 4 25\n9 49\na1 a1b []\na1b\n0\n", "ok"},
            {"program t; type A = array[Int32 range <>] of Int32; begin var p := "
             "new(A range 1..3);\n  p[4] := 1;\nend t.",
             "", "trap 100 at 2:4"},
            {"program t; type A = array[Int32 range <>] of Int32; begin var p := "
             "new(A range 1..3); dispose(p);\n  writeln(p[1]);\nend t.",
             "", "trap 105 at 2:12"},
            {"program t; type A = array[Int32 range <>] of Int32; begin var p := "
             "new(A range 1..3); dispose(p);\n  dispose(p);\nend t.",
             "", "trap 106 at 2:3"},
            {"program t; type A = array[Int32 range <>] of Int32; S = Int32 range "
             "1..10; B = array[S range <>] of Int32; begin var n: Int32 := 11;\n  "
             "var p := new(B range 1..n);\nend t.",
             "", "trap 101 at 2:12"},
            {"program t; type A = array[Int32 range <>] of Int32; begin var n: "
             "Int32 := 2147483647;\n  var p := new(A range -n..n);\nend t.",
             "", "trap 7 at 2:12"},
            /* length an Int64 whatever the index (§ 3.7): an array over a
               whole Byte, an enumeration; a length past an Int64 is out of
               memory when computed */
            {"program t; type Colour = (Red, Green, Blue); var b: array[Byte] of "
             "Byte; var c: array[Colour] of Int32; var u: array[UInt8] of Int8; "
             "begin for var i := low(b) to high(b) do b[i] := 255 - i; end; "
             "translate(b, 0, length(b), b); writeln(length(b), \" \", length(c), "
             "\" \", length(u), \" \", b[0], \" \", b[255], \" \", "
             "occurrences(b, 0, 256, \"\" & chr(7))); end t.",
             "256 3 256 0 255 1\n", "ok"},
            {"program t; type A = array[UInt64 range <>] of Byte; begin var n: "
             "UInt64 := high(UInt64);\n  var p := new(A range 0..n);\nend t.",
             "", "trap 7 at 2:12"},
            {"program t; var n: UInt64 := high(UInt64); begin\n  var a: "
             "array[UInt64 range 0..n] of Byte;\nend t.",
             "", "trap 7"},
            /* an aggregate is a value, computed whole, then assigned (§ 6.8):
               the target inside it, written by a call, a var parameter, a
               global seen through a parameter or an open array */
            {"program t; type V2 = record x, y: Float64; end; var v: V2 := {x: 1.0; y: 2.0}; a: array[Int32 range 1..2] of Int32 := {10, 20};\nbegin v := {x: v.y; y: v.x}; a := {a[2], a[1]}; writeln(v.x, \" \", v.y, \" \", a[1], \" \", a[2]); end t.",
             "2.0 1.0 20 10\n", "ok"},
            {"program t; type V2 = record x, y: Float64; end; var g: V2;\nfunction F(): Float64; begin g.x := 5.0; return 2.0; end F;\nbegin g := {x: 1.0; y: F()}; writeln(g.x, \" \", g.y); end t.",
             "1.0 2.0\n", "ok"},
            {"program t; type V2 = record x, y: Float64; end; var g: V2 := {x: 1.0; y: 2.0};\nprocedure S(var r: V2); begin r := {x: g.y; y: g.x}; end S;\nbegin S(g); writeln(g.x, \" \", g.y); end t.",
             "2.0 1.0\n", "ok"},
            /* two scalar out parameters on one element, the indices
               computed: allowed, and they go back from the left (§ 8.1) */
            {"program t; var v: array[Int32 range 1..2] of Int32 := {0, 0}; i, j: Int32 := 1;\nprocedure Two(out m, n: Int32); begin m := 1; n := 2; end Two;\nbegin Two(v[i], v[j]); writeln(v[1], \" \", v[2]); end t.",
             "2 0\n", "ok"},
            /* a global given by address to a routine that writes it is an
               error since § 8.1 judges aliases (L0102) */
            {"program t; type V2 = record x, y: Float64; end; var g: V2 := {x: 1.0; y: 2.0};\nprocedure D(r: V2); begin g := {x: r.y; y: r.x}; end D;\nbegin D(g); writeln(g.x, \" \", g.y); end t.",
             "", "errors L0102@3:9"},
            {"program t; var q: array[Int32 range 1..2] of Int32 := {1, 2};\nprocedure P(a: array[Int32 range <>] of Int32); begin q := {a[2], a[1]}; end P;\nbegin P(q); writeln(q[1], \" \", q[2]); end t.",
             "", "errors L0102@3:9"},
            {"program t; var a: Int32 := 1; b: Int32 := 2; c: array[Int32 range 1..2] of Boolean := {(a < b), true};\n  d: array[Int32 range 1..2] of Boolean := {not c[1], c[2]};\nbegin writeln(c[1], \" \", d[1], \" \", d[2]); end t.",
             "true false true\n", "ok"},
            {"program t; function F(k: Int32): Int32; begin write(k, \" \"); return k; end F;\nvar a: array[Int32 range 1..4] of Int32 := {2: F(1), 1: F(2), else F(3)};\nbegin writeln(a[1], a[2], a[3], a[4]); end t.",
             "1 2 3 2133\n", "ok"},
            {"program t; var z: Int32 := 0; i: Int32 := 5;\n  a: array[Int32 range 1..2] of Int32 := {1, 2};\n  b: array[Int32 range 1..2] of Int32 := {10 div z, a[i]};\nbegin end t.",
             "", "trap 11 at 3:46"},
            {"program t; type V2 = record x, y: Float64; end; P2 = record name: String; at: V2; end;\nconst Months: array[Int32 range 1..3] of String = {\"gen\", \"feb\", \"mar\"};\nfunction M(k: Int32): P2; const Base: V2 = {x: 0.5; y: 0.25}; begin return {name: Months[k] & \"!\"; at: {x: Base.x * Float64(k); y: Base.y}}; end M;\nbegin for var k: Int32 := 1 to 3 do var p: P2 := M(k); writeln(p.name, \" \", p.at.x, \" \", p.at.y); end; end t.",
             "gen! 0.5 0.25\nfeb! 1.0 0.25\nmar! 1.5 0.25\n", "ok"},
            {"program t; type Colour = (Red, Green, Blue); B = array[Boolean range <>] of Int32; E = array[Colour range <>] of Int32;\n  U = array[UInt32 range <>] of Int32; I = array[Int32 range <>] of Int32; P = array[Int32 range 1..9] of Int32;\nprocedure WB(w: B); begin writeln(low(w), \" \", high(w), \" \", length(w)); end WB;\nprocedure WE(w: E); begin writeln(ord(low(w)), \" \", ord(high(w)), \" \", length(w)); end WE;\nprocedure WU(w: U); begin writeln(low(w), \" \", high(w), \" \", length(w)); end WU;\nprocedure WI(w: I); begin writeln(low(w), \" \", high(w), \" \", length(w)); end WI;\nbegin WB({}); WE({}); WU({}); WI({}); WI({7, 8, 9}); WI({-2: 1, -1: 2}); WE({4, 5}); end t.",
             "true false 0\n1 0 0\n1 0 0\n0 -1 0\n0 2 3\n-2 -1 2\n0 1 2\n",
             "ok"},
            {"program t; procedure Q(n: Int32);\nvar a: array[Int32 range 1..n] of String := {\"x\" & \"1\", \"y\", else \"z\"};\nbegin writeln(a[1], a[n]); a := {1: \"p\", else \"q\"}; writeln(a[1], a[n]); end Q;\nbegin Q(3); Q(2); Q(1); end t.",
             "x1z\npq\nx1y\npq\n", "trap 108 at 2:45"},
            {"program t; type R = record s: String; n: Int32; end;\nbegin for var k: Int32 := 1 to 3 do var r: R := {s: str(k) & \"a\"; n: k}; r := {s: r.s & str(r.n); n: r.n * 2}; writeln(r.s, \" \", r.n); end; end t.",
             "1a1 2\n2a2 4\n3a3 6\n", "ok"},
            /* indices past Int64: the runs else fills, exact */
            {"program t; type U = UInt64 range 18446744073709551610..18446744073709551615; var c: array[U] of Char := {18446744073709551612: 'a', 18446744073709551614..18446744073709551615: 'b', else '.'};\nbegin for var i: U := low(U) to high(U) do write(c[i]); end; writeln(); end t.",
             "..a.bb\n", "ok"},
            /* records and arrays compared whole (§ 6.2): field by field, reals
               as reals (a NaN unequal to itself), by length and position, the
               first difference first, an invalid value before it an error at
               the operator; the left operand its value before the right one
               runs */
            {"program t; type V2 = record x, y: Float64; end; N = record s: String; b: BigInt; at: V2; p: ^Int32; end;\nvar a, b: N; z: Float64 := 0.0; q: ^Int32;\nbegin q := new(Int32); a := {s: \"ab\"; b: BigInt(10) ** 30; at: {x: 1.0; y: 0.0}; p: q}; b := a; b.s := \"a\" & \"b\"; write(a = b, \" \");\n  b.at.y := -0.0; write(a = b, \" \"); b.b := b.b + BigInt(1); write(a = b, \" \"); b.b := a.b; b.p := new(Int32); write(a <> b, \" \");\n  dispose(b.p); write(a = b, \" \"); b.p := q; a.at.x := z / z; b.at.x := a.at.x; writeln(a = a, \" \", a <> a, \" \", a = b); dispose(q);\nend t.",
             "true true false true false false true false\n", "ok"},
            {"program t; type S = array[Int32 range <>] of Int32; R = array[Int32 range <>] of Int32;\nfunction Eq(s: S; r: R): Boolean; begin return s = r; end Eq;\nvar a: array[Int32 range 1..3] of Int32 := {1, 2, 3}; b: array[Int32 range 5..7] of Int32 := {1, 2, 3};\n  e: array[Int32 range 1..0] of Int32; f: array[Int32 range 9..8] of Int32;\nbegin writeln(Eq(a, b), \" \", Eq(a, {1, 2, 3}), \" \", Eq(a, {1, 2}), \" \", Eq({1, 2, 4}, b), \" \", Eq(e, f), \" \", Eq(e, a), \" \", Eq({}, f));\n  writeln(a = {1, 2, 3}, \" \", {1, 2, 3} = a, \" \", a <> {1, 2, 4}); end t.",
             "true true false false true false true\ntrue true true\n", "ok"},
            {"program t; type R = record a: Int32; d: Int32 range 1..9; end;\nvar p, q: ^R;\nbegin p := new(R); q := new(R); p.a := 1; q.a := 2; writeln(p^ = q^); q.a := 1;\n  writeln(p^ = q^); end t.",
             "false\n", "trap 101 at 4:14"},
            {"program t; type R = record a: Int32; s: String; end; var g: R := {a: 1; s: \"x\"};\nfunction F(): R; begin g.a := 5; return {a: 5; s: \"x\"}; end F;\nbegin writeln(g = F(), \" \", g = F(), \" \", F() = g); end t.",
             "false true true\n", "ok"},
            {"program t; procedure D(n: Int32); var a, b: array[Int32 range 1..n] of String;\nbegin for var k := 1 to n do a[k] := str(k); b[k] := str(k); end; writeln(a = b, \" \", a = {\"1\", \"2\", \"3\"}, \" \", a = {\"1\", \"2\"});\n  b[n] := \"0\"; writeln(a = b, \" \", a <> b); end D;\nbegin D(3); end t.", "true true false\nfalse true\n",
             "ok"},
            {"program t; type A = array[Int32 range <>] of Int32;\nvar p, q: ^A;\nbegin p := new(A range 1..2); q := new(A range 3..4); p[1] := 7; q[3] := 7; writeln(p^ = q^, \" \", p^ = {7, 0}); dispose(q);\n  writeln(p^ = q^); end t.",
             "true true\n", "trap 105 at 4:14"},
            {"program t; type P2 = record name: String; n: Int32; end; T3 = array[Int32 range 1..3] of P2; Gr = array[Int32 range 1..2] of array[Int32 range 1..2] of Char;\nvar a, b: T3; g, h: Gr; c: Int32 := 0;\nbegin a := {{name: \"a\"; n: 1}, {name: \"b\"; n: 2}, {name: \"c\"; n: 3}}; b := a; g := {{'a', 'b'}, {'c', 'd'}}; h := g;\n  for var k: Int32 := 1 to 3 do if a = b then c := c + 1; end; b[k].name := b[k].name & \"!\"; end;\n  h[2][2] := 'e'; writeln(c, \" \", a = b, \" \", g = h, \" \", g <> h); end t.",
             "1 false false true\n", "ok"},
            {"program t; type R = record a: Int32; end; procedure Unused(x, y: R); begin if x = y then writeln(1); end; end Unused;\nbegin writeln(\"ok\"); end t.",
             "ok\n", "ok"},
            /* Colour(n), the inverse of ord (§ 6.6) */
            {"program t; type Colour = (Red, Green, Blue); var n: Int32 := 2; "
             "begin writeln(ord(Colour(n)), \" \", ord(Colour(1))); n := 3;\n  "
             "writeln(ord(Colour(n)));\nend t.",
             "2 1\n", "trap 103 at 2:15"},
            /* a real literal is exact until it takes a type (§ 2.4, § 4.2) */
            {"program t; const x = 1e400 / 1e390; var y: Float64 := x; begin "
             "writeln(y); end t.",
             "10000000000.0\n", "ok"},
            {"program t; type A = array[Int64 range <>] of Int64; begin var n: "
             "Int64 := 4611686018427387904;\n  var p := new(A range 0..n);\nend "
             "t.",
             "", "trap 7 at 2:12"},
            {"program t; type A = array[Int32 range <>] of Int32; begin var p := "
             "new(A range 1..3); var c: Int64 := -1;\n  move(p^, 1, p^, 1, "
             "c);\nend t.",
             "", "trap 101 at 2:3"},
            {"program t; type A = array[Int32 range <>] of Int32; begin var p := "
             "new(A range 1..3);\n  move(p^, 2, p^, 1, 3);\nend t.",
             "", "trap 100 at 2:3"},
            {"program t; type A = array[Int32 range <>] of Int32; begin var p := "
             "new(A range 1..3); var q := p; dispose(p);\n  move(q^, 1, q^, 2, "
             "0);\nend t.",
             "", "trap 105 at 2:3"},
            /* translate, reverse, occurrences (§ 9.5): a complement and its
               reverse, counts without overlaps, empty tracts that check no
               bound, a table translated through itself (read whole first),
               records with Strings reversed (counted as they were) */
            {"program t;\ntype Rec = record k: Int32; w: String; end;\nvar "
             "tbl: array[Byte] of Byte;\n  a: array[Int32 range 1..8] of "
             "Byte;\n  rs: array[Int32 range 1..3] of Rec;\nbegin\n  var s: "
             "String := \"GATTACAA\";\n  for var i := low(tbl) to high(tbl) do "
             "tbl[i] := i; end;\n  tbl[65] := 84; tbl[84] := 65; tbl[67] := 71; "
             "tbl[71] := 67;\n  for var i: Int32 := 1 to 8 do a[i] := "
             "s[Int64(i)]; end;\n  translate(a, 1, 8, tbl);\n  for var i: Int32 "
             ":= 1 to 8 do writebyte(a[i]); end;\n  writeln(\"\");\n  reverse(a, "
             "1, 8);\n  for var i: Int32 := 1 to 8 do writebyte(a[i]); end;\n  "
             "writeln(\"\");\n  writeln(occurrences(a, 1, 8, \"TT\"), \" \", "
             "occurrences(s, 1, 8, \"A\"), \" \", occurrences(\"aaaa\", 1, 4, "
             "\"aa\"), \" \", occurrences(a, 9, 0, \"x\"));\n  reverse(a, 30, "
             "0);\n  translate(a, -4, 0, tbl);\n  tbl[0] := 1; tbl[1] := 0;\n  "
             "translate(tbl, 0, 2, tbl);\n  writeln(tbl[0], \" \", tbl[1]);\n  "
             "for var i: Int32 := 1 to 3 do rs[i].k := i; rs[i].w := \"w\" & "
             "str(i); end;\n  reverse(rs, 1, 3);\n  writeln(rs[1].k, rs[1].w, "
             "\" \", rs[3].k, rs[3].w);\nend t.",
             "CTAATGTT\nTTGTAATC\n1 4 2 0\n0 1\n3w3 1w1\n", "ok"},
            {"program t; var a: array[Int32 range 1..8] of Byte; begin var c: "
             "Int64 := -1;\n  reverse(a, 1, c);\nend t.",
             "", "trap 101 at 2:3"},
            /* the count is an Int64 below an index without a sign too */
            {"program t; var a: array[UInt8 range 1..8] of Byte; begin var c: "
             "Int64 := -1;\n  reverse(a, 1, c);\nend t.",
             "", "trap 101 at 2:3"},
            {"program t; var a: array[Int32 range 1..8] of Byte; tbl: "
             "array[Byte] of Byte; begin\n  translate(a, 7, 3, tbl);\nend t.",
             "", "trap 100 at 2:3"},
            {"program t; var a: array[Int32 range 1..8] of Byte; begin\n  "
             "writeln(occurrences(a, 1, 8, \"\"));\nend t.",
             "", "trap 101 at 2:11"},
            {"program t; var a: array[Int32 range 1..8] of Byte; begin\n  "
             "writeln(occurrences(a, 1, 0, \"\"));\nend t.",
             "", "trap 101 at 2:11"},
            {"program t; type Bs = array[Int32 range <>] of Byte; begin var p := "
             "new(Bs range 1..3); dispose(p);\n  reverse(p^, 1, 1);\nend t.",
             "", "trap 105 at 2:3"},
            {"program t; type Bs = array[Int32 range <>] of Byte; begin var p := "
             "new(Bs range 1..3); var q := new(Bs range 1..1); dispose(q);\n  "
             "writeln(occurrences(p^, 1, 3, q^));\nend t.",
             "", "trap 105 at 2:11"},
            /* the destination out of its bounds; a dispose between the bounds
               and the copy; the bounds of a freed array are not read */
            {"program t; type A = array[Int32 range <>] of Int32; begin var p := "
             "new(A range 1..3);\n  move(p^, 1, p^, 2, 3);\nend t.",
             "", "trap 100 at 2:3"},
            {"program t; type A = array[Int32 range <>] of Int32; var q: ^A; "
             "function f(): Int64; begin dispose(q); return 1; end f; begin q := "
             "new(A range 1..3);\n  move(q^, 1, q^, 1, f());\nend t.",
             "", "trap 105 at 2:3"},
            {"program t; type A = array[Int32 range <>] of Int32; begin var p := "
             "new(A range 1..3); dispose(p);\n  writeln(p[99]);\nend t.",
             "", "trap 105 at 2:12"},
            /* licm keeps what the program sees: a dispose in the loop is seen
               at the next access; a write before a dangling access comes first
             */
            {"program t; type A = array[Int32 range <>] of Int32; begin var p := "
             "new(A range 1..3); var q := new(A range 1..3); p[1] := 7;\n  for var "
             "i: Int32 := 1 to 3 do if i = 2 then dispose(q); dispose(p); end; "
             "writeln(p[1]); end;\nend t.",
             "7\n", "trap 105 at 2:85"},
            {"program t; type A = array[Int32 range <>] of Int32; begin var p := "
             "new(A range 1..3); dispose(p); var i: Int32 := 0;\n  while i < 2 do "
             "writeln(i); i := p[1]; end;\nend t.",
             "0\n", "trap 105 at 2:36"},
            {"program t; type A = array[Int32 range <>] of Int32; begin var p := "
             "new(A range 1..3); dispose(p); var s: Int32 := 0; var n: Int32 := 0; "
             "for var i: Int32 := 1 to n do s := s + p[i]; end; writeln(s);\nend "
             "t.",
             "0\n", "ok"},
            /* calls without end: stack overflow, never a crash (§ 10.1) */
            {"program t; function f(n: Int64): Int64; begin return f(n + 1) + 1; "
             "end f; begin\n  writeln(f(0));\nend t.",
             "", "trap 28 at 1:54"},
            /* Strings in records, arrays and new: copied, returned, passed,
               disposed, in a loop and in a computed array, counted right */
            {"program t; type S = record n: Int32; s: String; end; var a: "
             "array[Int32 range 1..3] of S; g: S; q: ^S; function mk(k: Int32): S; "
             "var r: S; begin r.n := k; r.s := \"k\" & str(k); return r; end mk; "
             "procedure show(x: S); begin writeln(x.n, \" \", x.s); end show; begin "
             "for var i: Int32 := 1 to 3 do a[i] := mk(i); var l: S; l.s := l.s & "
             "\"+\"; write(l.s); end; writeln(); g := a[2]; a[2] := a[2]; show(g); "
             "q := new(S); q^ := a[3]; var c := q^; show(c); dispose(q); var n: Int32 := 2; var "
             "d: array[Int32 range 1..n] of S; d[1] := a[1]; show(d[1]); end t.",
             "+++\n2 k2\n3 k3\n1 k1\n", "ok"},
            /* a record assigned is copied, from the right to the left */
            {"program t; type Pair = record a, b: Int32; end; var u, w: Pair; begin "
             "u.a := 1; u.b := 2; w := u; w.a := 5; writeln(u.a, \" \", w.a, \" \", "
             "w.b); end t.",
             "1 5 2\n", "ok"},
            /* new gives values outside a narrow range, caught when read through
               a pointer; a copy carries them, and its reads are checked too
               (§ 4.5) */
            {"program n; type Small = Int32 range 4..9; Tiny = UInt8 range 0..3; "
             "Rec = record a: Small; b: Int32; c: Tiny; v: array[Int32 range 1..5] "
             "of Small; end; Ptr = ^Rec; var p: Ptr := nil; r: Rec; begin p := "
             "new(Rec); writeln(p.b); p.a := 5; writeln(p.a); r := p^; "
             "writeln(r.c, \" \", r.v[3]);\n  writeln(p.c); end n.",
             "0\n5\n", "trap 101 at 1:268"},
            {"program n; type Small = Int32 range 4..9; Rec = record v: "
             "array[Int32 range 1..5] of Small; end; Ptr = ^Rec; var p: Ptr := nil; "
             "begin p := new(Rec); p.v[2] := 7; writeln(p.v[2]);\n  "
             "writeln(p.v[5]); end n.",
             "7\n", "trap 101 at 2:14"},
            {"program n; type Small = Int32 range 4..9; SP = ^Small; var q: SP := "
             "nil; begin q := new(Small);\n  writeln(q^); end n.",
             "", "trap 101 at 2:12"},
            /* ** at run time: checked on numbers, modular on Bits, any unsigned
               exponent */
            {"program w; var a: UInt8 := 3; b: Bits8 := 3; c: Int64 := 1; d: Bits8 "
             ":= 2; n: UInt64 := 18446744073709551615; begin writeln(a ** 4, \" \", b "
             "** 7, \" \", c ** n, \" \", d ** n); end w.",
             "81 139 1 0\n", "ok"},
            {"program w; var a: Int8 := 3; n: Int32 := 5; begin writeln(a ** 4); "
             "writeln(a ** n); end w.",
             "81\n", "trap 6"},
            {"program w; var a: UInt32 := 2; n: Int32 := 32; begin writeln(a ** n); "
             "end w.",
             "", "trap 6"},
            /* reals: abs clears the sign (IEEE 754), a constant -0.0 is the
               rational 0, a conversion fits by the exact bounds */
            {"program f; var z: Float64 := 0.0; begin writeln(abs (-(z)), \" \", "
             "-(z), \" \", -0.0); end f.",
             "0.0 -0.0 0.0\n", "ok"},
            {"program f; type R = Int64 range 0..9007199254740993; var a: Float64 := "
             "9007199254740992.0; b: Float64 := 9007199254740994.0; begin "
             "writeln(R(a)); writeln(R(b)); end f.",
             "9007199254740992\n", "trap 103"},
            /* a negative exponent is a range error, the exponent a Natural */
            {"program w; var a: Int64 := 1; e: Int32 := -1; begin writeln(a ** 0); "
             "writeln(a ** e); end w.",
             "1\n", "trap 101"},
            /* succ and pred are checked, before the step (pred of the first
               gave 255) */
            {"program e; type Color = (Red, Green, Blue); var c: Color := Red; "
             "begin writeln(ord(succ(c))); writeln(ord(pred(c))); end e.",
             "1\n", "trap 101"},
            {"program e; var a: UInt64 := 18446744073709551615; b: Int8 := -128; "
             "begin writeln(pred(a), \" \", succ(b)); writeln(succ(a)); end e.",
             "18446744073709551614 -127\n", "trap 101"},
            /* out: copied back at the return, given a value on every path */
            {"program o; var g: Int32 := 0; procedure Set(var x: Int32); begin x "
             ":= 7; end Set; procedure P(out r: Int32); begin r := 1; writeln(g); "
             "Set(r); writeln(g, \" \", r); end P; begin P(g); writeln(g); end o.",
             "0\n0 7\n7\n", "ok"},
            {"program o; procedure Get(out r: Int32; x: Int32); begin if x > 0 then "
             "r := x; end; end Get; var v: Int32 := 0; begin Get(v, 1); end o.",
             "", "errors L0056@1:22"},
            {"program o; procedure Get(out r: Int32); begin writeln(r); r := 1; end "
             "Get; var v: Int32 := 0; begin Get(v); end o.",
             "", "errors L0053@1:55"},
            /* the target of an assignment before its value */
            {"program p;\nvar a: array[Int32 range 1..3] of Int32; z: Int32 := "
             "0;\nbegin\n  a[1 div z] := 7 div z;\nend p.",
             "", "trap 11 at 4:7"},
            {"program p; var a: array[Int32 range 1..3] of Int32; function F(): "
             "Int32; begin writeln(\"value\"); return 1; end F; function G(): "
             "Int32; begin writeln(\"index\"); return 1; end G; begin a[G()] := "
             "F(); end p.",
             "index\nvalue\n", "ok"},
            /* abs of a number without a sign is the number (found by the random
               programs: it was taken as signed) */
            {"program p; var u: UInt16 := 65534; b: UInt8 := 200; begin "
             "writeln(abs (u), \" \", abs (b)); end.",
             "65534 200\n", "ok"},
            /* checked on the SSA form */
            {"program p; var x: Int32; begin var y: Int32; writeln(y); end.",
             "", "errors L0053@1:54"},
            {"program p; var b: Boolean := true; begin var y: Int32; if b then y := "
             "1; end; writeln(y); end.",
             "", "errors L0053@1:87"},
            {"program p; var b: Boolean := true; begin var y: Int32; if b then y := "
             "1; else y := 2; end; writeln(y); end.",
             "1\n", "ok"},
            {"program p; function f(x: Int32): Int32; begin if x > 0 then return 1; "
             "end; end; begin writeln(f(1)); end.",
             "", "errors L0052@1:21"},
            /* routines nested in a routine (§ 8.9) */
        /* definite assignment through the calls of nested routines (§ 5.5): an out parameter assigned on every path, on one */
            {"program p; procedure A(out n: Int32); procedure B(); begin n := 2; end; begin B(); end; var g: Int32; begin A(g); writeln(g); end.",
             "2\n", "ok"},
            {"program p; procedure A(out n: Int32; c: Boolean); procedure B(); begin if c then n := 2; end; end; begin B(); end; var g: Int32; begin A(g, true); writeln(g); end.",
             "", "errors L0056@1:22"},
        /* a read before a write of its own; a write of its own first; Reset() that assigns */
            {"program p; procedure A(); var t: Int32; procedure B(); begin t := t + 1; end; begin B(); end; begin A(); end.",
             "", "errors L0053@1:85"},
            {"program p; procedure A(); var t: Int32; procedure B(); begin t := 0; t := t + 1; end; begin B(); writeln(t); end; begin A(); end.",
             "1\n", "ok"},
            {"program p; procedure A(); var t: Int32; procedure R(); begin t := 0; end; procedure B(); begin t := t + 1; end; begin R(); B(); writeln(t); end; begin A(); end.",
             "1\n", "ok"},
        /* a call inside a nested routine counts at its place: after t := 0, before it */
            {"program p; procedure A(); var t: Int32; procedure B(); begin writeln(t); end; procedure C(); begin t := 0; B(); end; begin C(); writeln(t); end; begin A(); end.",
             "0\n0\n", "ok"},
            {"program p; procedure A(); var t: Int32; procedure B(); begin writeln(t); end; procedure C(); begin B(); t := 0; end; begin C(); writeln(t); end; begin A(); end.",
             "", "errors L0053@1:124"},
        /* recursive nested routines: the writes grow from none (a write only through the other is not counted), the reads are closed */
            {"program p; procedure A(); var t: Int32; procedure E(k: Int32); begin if k > 0 then O(k - 1); else t := 1; end; end; procedure O(k: Int32); begin t := 2; if k > 0 then E(k - 1); end; end; begin E(3); writeln(t); end; begin A(); end.",
             "2\n", "ok"},
            {"program p; procedure A(); var t: Int32; procedure E(k: Int32); begin if k > 0 then O(k - 1); else t := 1; end; end; procedure O(k: Int32); begin if k > 0 then E(k - 1); else t := 2; end; end; begin E(3); writeln(t); end; begin A(); end.",
             "", "errors L0053@1:213"},
            {"program p; procedure A(); var u: Int32; procedure E(k: Int32); begin if k > 0 then O(k - 1); end; end; procedure O(k: Int32); begin writeln(u); if k > 0 then E(k - 1); end; end; begin E(3); u := 1; end; begin A(); end.",
             "", "errors L0053@1:185"},
        /* a nested function that assigns: in the second operand of and, in the condition of if */
            {"program p; procedure A(); var t: Int32; function F(): Boolean; begin t := 1; return true; end; var b: Boolean := false; begin if b and F() then writeln(t); end; writeln(t); end; begin A(); end.",
             "", "errors L0053@1:170"},
            {"program p; procedure A(); var t: Int32; function F(): Boolean; begin t := 1; return true; end; var b: Boolean := true; begin if b and F() then writeln(t); end; end; begin A(); end.",
             "1\n", "ok"},
            {"program p; procedure A(); var t: Int32; function F(): Boolean; begin t := 1; return true; end; begin if F() then writeln(t); end; writeln(t); end; begin A(); end.",
             "1\n1\n", "ok"},
        /* assigned on one path, and a path that halts */
            {"program p; procedure A(c: Boolean); var x: Int32; procedure B(); begin if c then x := 5; end; end; begin B(); writeln(x); end; begin A(true); end.",
             "", "errors L0053@1:119"},
            {"program p; procedure A(c: Boolean); var x: Int32; procedure B(); begin if c then x := 5; else halt(3); end; end; begin B(); writeln(x); end; begin A(false); end.",
             "", "halt 3"},
        /* recursion, return inside, default values and names */
            {"program p; function A(n: Int32): Int32; function B(k: Int32): Int32; begin if k = 0 then return 0; end; return n + B(k - 1); end; begin return B(n); end; begin writeln(A(4)); end.",
             "16\n", "ok"},
            {"program p; procedure A(); procedure B(); begin return; writeln(1); end; begin B(); writeln(2); end; begin A(); end.",
             "2\n", "ok"},
            {"program p; procedure A(); procedure B(k: Int32 := 3; m: Int32 := 4); begin writeln(k, m); end; begin B(m => 1); B(); end; begin A(); end.",
             "31\n34\n", "ok"},
            {"program p; procedure A(); var n: Int32 := 0; procedure B(); begin n := n + 1; if n < 5 then B(); end; end; begin B(); writeln(n); end; begin A(); end.",
             "5\n", "ok"},
        /* without overload a nested routine hides the name; with it, it joins and hides the homograph */
            {"program p; function Max(a, b: Int32): Int32; begin if a > b then return a; end; return b; end; procedure A(); function Max(a, b: Float64): Float64; begin if a > b then return a; end; return b; end; begin writeln(Max(1, 2)); end; begin A(); end.",
             "2.0\n", "ok"},
            {"program p; function Max(a, b: Int32): Int32; overload; begin if a > b then return a; end; return b; end; function Max(a, b: Float64): Float64; overload; begin return 0.0; end; procedure A(); function Max(a, b: Float64): Float64; overload; begin if a > b then return a; end; return b; end; procedure B(); begin writeln(Max(Int32(1), 2), \" \", Max(1.5, 0.5)); end; begin B(); writeln(Max(Int32(3), 4), \" \", Max(2.5, 0.5)); end; begin A(); writeln(Max(2.5, 0.5)); end.",
             "2 1.5\n4 2.5\n0.0\n", "ok"},
            {"program p; function Max(a, b: Int32): Int32; overload; begin if a > b then return a; end; return b; end; procedure A(); function Max(a, b: Int32): Int32; overload; begin return 99; end; begin writeln(Max(1, 2)); end; begin A(); end.",
             "99\n", "ok"},
        /* the environment: scalars, a String, a record, var and out, an open array, a computed array, a function result */
            {"program p; type Pr = record a, b: Int32; end; procedure A(var acc: Int64; k: Int32; out last: Int32; r: Pr; v: array[Int32 range <>] of Int32); var n: Int32 := 0; s: String := \"s\"; d: array[Int32 range 1..k] of Int32; function Get(): Pr; begin return {a: r.b; b: n}; end; procedure Add(x: Int32); begin acc := acc + Int64(x); n := n + 1; last := x; s := s & \"+\"; d[n] := v[low(v) + n - 1]; end; begin Add(1); Add(2); writeln(acc, \" \", n, \" \", s, \" \", d[1] + d[2], \" \", Get().a, Get().b); end; var g: Int64 := 10; l: Int32; begin A(g, 2, l, {a: 1; b: 7}, {5, 6}); writeln(g, \" \", l); end.",
             "13 2 s++ 11 72\n13 2\n", "ok"},
            /* procedural types (§ 3.15): values, calls through them, nil, conversions, constants and data, defaults, fields, a local without a value */
            {"program p; type TC = function(a, b: Int32): Boolean; function L(x, y: Int32): Boolean; begin return x < y; end; var c: TC := L; begin writeln(c(1, 2)); end.",
             "true\n", "ok"},
            {"program p; type S = Int32 range 1..9; type TC = function(a: S): Boolean; function L(x: S): Boolean; begin return x < 3; end; var c: TC := L; begin writeln(c(2)); end.",
             "true\n", "ok"},
            {"program p; type TC = function(a: Int32 range 1..9): Boolean; function L(x: Int32 range 1..9): Boolean; begin return x < 3; end; var c: TC := L; begin writeln(c(2)); end.",
             "true\n", "ok"},
            {"program p; type TC = function(a: Int32): Boolean; TD = function(a: Int32): Boolean; function L(x: Int32): Boolean; begin return x > 0; end; var c: TC := L; d: TD; begin d := TD(c); writeln(d(1), \" \", TD(nil) = nil); c := nil; d := TD(c); writeln(d = nil); end.",
             "true true\ntrue\n", "ok"},
            {"program p; type TC = function(a: Int32): Boolean; function L(x: Int32): Boolean; begin return x > 0; end; var c: TC := L; begin writeln(c = L, \" \", L <> c); end.",
             "true false\n", "ok"},
            {"program p; type V = record a: Int32; end; TF = function(v: V): String; function str(v: V): String; overload; begin return \"v\"; end; var f: TF := str; u: V; begin writeln(f(u)); end.",
             "v\n", "ok"},
            {"program p; type TC = function(a, b: Int32): Boolean; function Less(a, b: Int32): Boolean; overload; begin return a < b; end; function Less(a, b: Float64): Boolean; overload; begin return a < b; end; var c: TC := Less; begin writeln(c(2, 1)); end.",
             "false\n", "ok"},
            {"program p; type TC = function(a, b: Int32): Boolean; function Less(a, b: Int32): Boolean; overload; begin return a < b; end; procedure Sort(c: TC); begin writeln(c(1, 2)); end; procedure A(); function Less(a, b: Float64): Boolean; overload; begin return a > b; end; begin Sort(Less); end; begin A(); end.",
             "true\n", "ok"},
            {"program p; type TC = function(a: Int32): Int32; function F(a: Int32): Int32; begin return a + 1; end; function G(a: Int32): Int32; begin return a * 2; end; const T: array[Int32 range 1..2] of TC = {F, G}; K: TC = G; var v: array[Int32 range 1..2] of TC := {G, F}; begin writeln(T[1](1), T[2](1), K(5), v[1](3), v[2](3), \" \", T[1] = F, K = T[2]); end.",
             "221064 truetrue\n", "ok"},
            {"program p; type TC = function(a: Int32): Int32; function F(a: Int32): Int32; begin return a + 1; end; procedure Q(c: TC := F); begin writeln(c(1)); end; begin Q(); end.",
             "2\n", "ok"},
            {"program p; type TC = function(a: Int32): Int32; TR = record f: TC; n: Int32; end; function F(a: Int32): Int32; begin return a + 1; end; var r: TR; q: ^TR; begin writeln(r.f = nil); r.f := F; writeln(r.f(1)); q := new(TR); writeln(q.f = nil); q.f := r.f; writeln(q.f(2)); dispose(q); end.",
             "true\n2\ntrue\n3\n", "ok"},
            {"program p; type TC = function(a: Int32): Int32; function F(a: Int32): Int32; begin return a + 1; end; procedure A(); var c: TC; begin writeln(c(1)); end; begin A(); end.",
             "", "errors L0053@1:143"},
            /* the name of a routine as an argument goes to the parameter of
               its profile: one Sort takes one Less (§ 8.8) */
            {"program p; type TC = function(a, b: Int32): Boolean; function Less(a, b: Int32): Boolean; overload; begin return a < b; end; function Less(a, b: Float64): Boolean; overload; begin return a < b; end; procedure Sort(c: TC); overload; begin writeln(\"by \", c(1, 2)); end; procedure Sort(n: Int32); overload; begin writeln(n); end; begin Sort(Less); Sort(3); end.",
             "by true\n3\n", "ok"},
            /* a conversion of a constant is a constant (§ 4.3, § 6.6) */
            {"program p; type TC = function(a: Int32): Int32; TD = function(a: Int32): Int32; function F(a: Int32): Int32; begin return a + 1; end; const K: TC = F; K2: TD = TD(K); Z: TD = TD(nil); begin writeln(K2(1), \" \", Z = nil); end.",
             "2 true\n", "ok"},
            /* a call through nil stops before the arguments (§ 7.7) */
            {"program p; type TC = procedure(a: Int32); function F(a: Int32): Int32; begin writeln(\"arg\"); return a; end; var c: TC; begin c(F(1)); end.",
             "", "trap 102"},
            /* records and arrays as results: into a slot of the caller */
            {"program p;\ntype V = record x, y: Int32; end;\n"
             "type A = array[Int32 range 1..4] of Int64;\n"
             "function mk(a, b: Int32): V; var r: V; begin r.x := a; r.y := b; "
             "return r; end mk;\n"
             "function sq(n: Int64): A; var r: A;\nbegin\n"
             "  for var i: Int32 := 1 to 4 do r[i] := n * Int64(i); end;\n"
             "  if n > 100 then return sq(n div 2); end;\n  return r;\nend sq;\n"
             "function sw(v: V): V; begin return mk(v.y, v.x); end sw;\n"
             "var g: V; h: A;\nbegin\n  g := sw(mk(3, 4));\n"
             "  writeln(g.x, \" \", g.y, \" \", mk(7, 8).y, \" \", sq(5)[3], \" \", "
             "sq(300)[4]);\n"
             "  h := sq(2); var w := sw(sw(mk(9, 10)));\n"
             "  writeln(h[1] + h[4], \" \", w.x);\nend.",
             "4 3 8 15 300\n10 9\n", "ok"},
            {"program p; type V = record x: Int32; end; function f(b: Boolean): V; "
             "var r: V; begin if b then return r; end; end; begin end.",
             "", "errors L0052@1:52"},
            /* computed arrays: freed at the end of their list, and on exit,
               continue and return */
            {"program p;\nfunction f(k: Int32): Int64;\n"
             "var a: array[Int32 range 1..k] of Int64;\nbegin\n  a[k] := 7;\n"
             "  for var i := 1 to k do\n"
             "    var b: array[Int32 range 0..i] of Int64;\n"
             "    if i = 2 then continue; end;\n"
             "    var c: array[Int32 range 0..i] of Int64;\n"
             "    exit when i = 4;\n"
             "    loop var d: array[Int32 range 0..i] of Int8; exit; end;\n"
             "    continue when i = 1;\n"
             "    if i = 5 then return a[k]; end;\n  end;\n"
             "  return a[k] + 1;\nend f;\n"
             "begin\n  writeln(f(3), \" \", f(6));\n"
             "  for var j: Int32 := 1 to 3 do var e: array[Int32 range 1..j] of "
             "Int32; e[j] := j; write(e[j]); end;\n  writeln();\nend.",
             "8 8\n123\n", "ok"},
            {"program p; type R = record a: Int32; end; var q: ^R; begin q := "
             "new(R); q.a := 1; end.",
             "", "ok, 1 live"},
            /* an integer to Float32 rounded once: through a double, 2^60 + 2^36
               + 1 would lose its last bit and tie down to 2^60 */
            {"program p; var i: Int64 := 1152921573326323713; u: UInt64 := "
             "9223372586610589697; begin writeln(Float32(i), \" \", Float32(u)); "
             "end.",
             "1.1529216e+18 9.223373e+18\n", "ok"},
            /* chr is checked at its name, s[i] at the [ */
            {"program p; var n: Int32 := 1114112; begin writeln(chr(n)); end.",
             "", "trap 103 at 1:51"},
            {"program p; var s: String := \"ab\"; i: Int64 := 3; begin "
             "writeln(s[i]); end.",
             "", "trap 100 at 1:65"},
            /* copy: from 1 on, a count from 0, cut short past the end; its
               arguments from left to right */
            {"program p; var s: String := \"abc\"; begin writeln(copy(s, 3, 5), "
             "\"|\", copy(s, 5, 1), \"|\", copy(s, 1, 0), \"|\", copy(s, 2, 2)); "
             "end.",
             "c|||bc\n", "ok"},
            {"program p; var s: String := \"abc\"; k: Int64 := 0; begin "
             "writeln(copy(s, k, 1)); end.",
             "", "trap 101 at 1:65"},
            {"program p; var s: String := \"abc\"; k: Int64 := -1; begin "
             "writeln(copy(s, 1, k)); end.",
             "", "trap 101 at 1:66"},
            {"program p; var z: Int64 := 0; m: Int64 := 9223372036854775807; begin "
             "writeln(copy(\"ab\", 1 div z, m + 1)); end.",
             "", "trap 11"},
            /* a record or an array variable without a value (§ 4.5): its narrow
               scalars are not valid, even where 0 would be, and a read of one
               is caught at the . or the [ */
            {"program p; type S = Int32 range -5..5; R = record a: Int32; b: S; "
             "end; var g: R; begin writeln(g.a); writeln(g.b); end.",
             "0\n", "trap 101 at 1:111"},
            {"program p; type S = Int32 range -5..5; procedure q(); var a: "
             "array[Int32 range 1..3] of S; begin a[2] := 0; writeln(a[2]); "
             "writeln(a[3]); end q; begin q(); end.",
             "0\n", "trap 101 at 1:133"},
            {"program p; type S = Int32 range -5..5; procedure q(n: Int32); var a: "
             "array[Int32 range 1..n] of S; begin a[1] := 1; writeln(a[1]); "
             "writeln(a[n]); end q; begin q(1); q(9); end.",
             "1\n1\n1\n", "trap 101 at 1:141"},
            /* a for over the bounds of x leaves out the checks of x[i] only
               when x keeps its bounds: a string assigned in the loop, a global
               one a routine may assign, one passed as var, another array, i - 1
               as the low bound keep them */
            {"program p; procedure q(); var s: String := \"abc\"; begin for var i: Int64 := 1 to length(s) do s := copy(s, 1, 1); writeln(s[i]); end; end q; begin q(); end.",
             "97\n", "trap 100 at 1:124"},
            {"program p; var g: String := \"abc\"; procedure cut(); begin g := \"a\"; end cut; begin for var i: Int64 := 1 to length(g) do cut(); writeln(g[i]); end; end.",
             "97\n", "trap 100 at 1:138"},
            {"program p; procedure cut(var t: String); begin t := \"a\"; end cut; procedure q(); var s: String := \"abc\"; begin for var i: Int64 := 1 to length(s) do cut(s); writeln(s[i]); end; end q; begin q(); end.",
             "97\n", "trap 100 at 1:167"},
            {"program p; var a: array[Int32 range 1..3] of Int32; b: array[Int32 range 1..2] of Int32; begin for var i := low(a) to high(a) do writeln(b[i]); end; end.",
             "0\n0\n", "trap 100 at 1:139"},
            {"program p; var a: array[Int32 range 1..3] of Int32; begin for var i := low(a) to high(a) do for var j := i - 1 to high(a) do writeln(a[j]); end; end; end.",
             "", "trap 100 at 1:135"},
            /* checks turned off (§ 9): in the whole file, in a routine, to the
               end of a list of statements; unsuppress turns them back on. Where
               one would fail the behaviour is undefined: here the value goes on
             */
            {"program p; pragma suppress(range_check); type P = Int32 range 0..100; var x: P; y: Int32 := 200; begin x := y; writeln(x); end.",
             "200\n", "ok"},
            {"program p; type P = Int32 range 0..100; var x: P; y: Int32 := 200; procedure q(); pragma suppress(range_check); var z: P; begin z := y; writeln(z); end q; begin q(); x := y; end.",
             "200\n", "trap 101 at 1:167"},
            {"program p; type P = Int32 range 0..100; var x: P; y: Int32 := 200; begin for var i: Int32 := 1 to 2 do pragma suppress(range_check); x := y; writeln(x); end; x := y; end.",
             "200\n200\n", "trap 101 at 1:159"},
            {"program p; pragma suppress(all_checks); type P = Int32 range 0..100; var x: P; y: Int32 := 200; a: Int8 := 100; begin a := a + a; writeln(a); if y > 0 then pragma unsuppress(range_check); x := y; end; end.",
             "-56\n", "trap 101 at 1:189"},
            /* a NaN is nan with decimals too, whatever its sign bit (0 / 0 sets
               it on x86) */
            {"program p; var z: Float64 := 0.0; begin writeln((z / z):0:2, \" \", "
             "(-(z / z)):5:1, \"|\"); end.",
             "nan   nan|\n", "ok"},
            /* BigInt: rounding to reals once and straight to the type, from
               reals half away from zero, conversions to integers at their
               bounds, comparison by value; in records, arrays, new, parameters;
               val and str; powers of 0, 1, -1; the signs of div, rem, mod; the
               traps */

            {"program p;\nvar b: BigInt := 9007199254740993; c: BigInt := 1152921573326323713;\n  d: BigInt := 340282356779733661637539395458142568448; z: Float64 := 0.0;\n  two: BigInt := 2;\nbegin\n  writeln(Float64(b), \" \", Float64(b + 2), \" \", Float32(BigInt(16777219) + b - b));\n  writeln(Float32(c), \" \", Float32(d), \" \", Float32(d - 1), \" \", Float64(-d * d * d * d * d * d * d * d * d));\n  writeln(BigInt(z + 0.5), \" \", BigInt(z - 1.5), \" \", BigInt(z + 2.5), \" \", BigInt(z + 1e20));\n  writeln(Int64(-two ** 63), \" \", UInt64(two ** 64 - 1), \" \", Bits8(-b), \" \", Bits64(-b), \" \", Int8(-two ** 7), \" \", Int16(-b div 1000000000000));\n  writeln(two ** 64 = BigInt(18446744073709551615) + 1, \" \", b <> b + 0, \" \", -b < b, \" \", -b < -two, \" \", two < -b);\nend.",
             "9007199254740992.0 9007199254740996.0 16777220.0\n1.1529216e+18 inf 3.4028235e+38 -inf\n1 -2 3 100000000000000000000\n-9223372036854775808 18446744073709551615 255 18437736874454810623 -128 -9007\ntrue false true true false\n",
             "ok"},
            {"program p;\ntype Rec = record n: BigInt; s: String; end;\n  Arr = array[Int32 range 1..2] of BigInt;\n  Open = array[Int32 range <>] of BigInt;\nvar r: Rec; a: Arr; p: ^Rec; q: ^Open;\nprocedure Twice(var x: BigInt; y: BigInt; out z: BigInt);\nbegin\n  x := x * 2; z := y + x;\nend Twice;\nbegin\n  r.n := 10 ** 25; a[2] := r.n; r.n := r.n + 1;\n  p := new(Rec); p.n := a[2] * a[2]; p.s := str(p.n);\n  writeln(r.n, \" \", a[1], \" \", a[2], \" \", p.s);\n  dispose(p);\n  q := new(Open range 1..3);\n  q[3] := -a[2]; writeln(q[1], \" \", q[3]);\n  dispose(q);\n  var x: BigInt := 3; var z: BigInt;\n  Twice(x, BigInt(4), z);\n  writeln(x, \" \", z, \"|\", x:5, \"|\", str(z * (-1)));\n  var v: BigInt := 7;\n  writeln(val(\"  +1_000_000_000_000_000_000_000 \", v), \" \", v, \" \", val(\"12.0\", v), \" \", v);\nend.",
             "10000000000000000000000001 0 10000000000000000000000000 100000000000000000000000000000000000000000000000000\n0 -10000000000000000000000000\n6 10|    6|-10\ntrue 1000000000000000000000 false 1000000000000000000000\n",
             "ok"},
            {"program p;\nvar n: Int32 := -1; e: UInt64 := 18446744073709551615; b: BigInt := 5;\nbegin\n  writeln(BigInt(-1) ** e, \" \", BigInt(0) ** e, \" \", BigInt(1) ** e, \" \", BigInt(0) ** 0, \" \", b ** 3);\n  writeln(b ** n);\nend.",
             "-1 0 1 1 125\n", "trap 101 at 5:13"},
            {"program p;\nvar b: BigInt := 7; z: BigInt := 0;\nbegin\n  writeln(b div 2, \" \", b rem (-2), \" \", b mod (-2), \" \", (-b) mod 2);\n  writeln(b div z);\nend.",
             "3 1 -1 1\n", "trap 11 at 5:13"},
            {"program p; var z: Float64 := 0.0; begin writeln(BigInt(z / z)); end.",
             "", "trap 103 at 1:49"},
            {"program p; var b: BigInt := 2; begin writeln(Int64(b ** 63 - 1)); writeln(Int64(b ** 63)); end.",
             "9223372036854775807\n", "trap 103 at 1:75"},
            /* C strings (§ 9.9): made, read, read n bytes, read from a buffer,
           freed; CBool and the C types by name; a 0 inside, nil, a negative
           count, a count past the buffer */
            {"program p;\nvar s: CString; t: CString; buf: array[Int32 range 1..4] of Byte; q: CPointer; b: CBool;\nbegin\n  writeln(s = nil, \" \", q = nil);\n  s := newcstring(\"ciao, mondo\");\n  writeln(cvalue(s), \"|\", cvalue(s, 4), \"|\", length(cvalue(s, 0)));\n  t := s;\n  freecstring(s);\n  writeln(s = nil, \" \", t = nil);\n  buf[1] := 104; buf[2] := 105; buf[3] := 0; buf[4] := 33;\n  writeln(cvalue(buf, 2), \"|\", length(cvalue(buf, 4)));\n  b := CBool(true);\n  writeln(Boolean(b), \" \", not b, \" \", CInt(7) * CInt(6), \" \", CLong(3) + 4);\nend.",
             "true true\nciao, mondo|ciao|0\ntrue false\nhi|4\ntrue false 42 7\n",
             "ok"},
            {"program p; var s: CString; begin s := newcstring(\"a\" & chr(0) & \"b\"); end.",
             "", "trap 101 at 1:39"},
            {"program p; var s: CString; begin writeln(cvalue(s)); end.", "",
             "trap 102 at 1:42"},
            {"program p; var s: CString; n: Int64 := -1; begin s := newcstring(\"x\"); writeln(cvalue(s, n)); end.",
             "", "trap 101 at 1:80"},
            {"program p; var buf: array[Int32 range 1..4] of Byte; n: Int64 := 5; begin writeln(cvalue(buf, n)); end.",
             "", "trap 100 at 1:83"},
            {"program p; var buf: array[Int32 range 1..4] of Byte; n: Int64 := -1; begin writeln(cvalue(buf, n)); end.",
             "", "trap 101 at 1:84"},
            /* a width counts characters, not bytes */
            {"program p; var s: String := \"\xc3\xa8\xe2\x82\xac\"; begin writeln(s:5, "
             "\"|\", 'x':3, \"|\"); end.",
             "   \xc3\xa8\xe2\x82\xac|  x|\n", "ok"},
            /* short routines put in line at -O1 (OPTDIFF): a local array
               starts from zero at each call, a trap is where it is in the
               routine, halt stops there, strings go in and out */
            {"program p; function f(k: Int32): Int32; var a: array[Int32 range "
             "1..2] of Int32; begin a[1] := a[1] + k; return a[1]; end; begin for "
             "var i: Int32 := 1 to 3 do write(f(i)); end; writeln(); end.",
             "123\n", "ok"},
            {"program p; function g(x: Int32): Int32; begin return 12 div x; end; "
             "begin for var i: Int32 := 2 downto 0 do write(g(i)); end; end.",
             "612", "trap 11 at 1:57"},
            {"program p; procedure h(x: Int32); begin if x = 2 then halt(3); end; "
             "write(x); end; begin for var i: Int32 := 0 to 5 do h(i); end; end.",
             "01", "halt 3"},
            {"program p; var t: String := \"\"; function tag(s: String; n: Int32): "
             "String; begin return s & str(n); end; begin for var i: Int32 := 1 to "
             "3 do t := t & tag(\"a\", i); end; writeln(t); end.",
             "a1a2a3\n", "ok"},
            /* arrays of more indices with computed bounds, made by new,
               compared whole, given aggregates */
            {"program p; type Mt = array[Int64 range <>, Int64 range <>] of Int64; function total(m: Mt): Int64; begin var s: Int64 := 0; for var i := low(m, 1) to high(m, 1) do for var j := low(m, 2) to high(m, 2) do s := s + m[i, j]; end; end; return s; end; function same(a, b: Mt): Boolean; begin return a = b; end; procedure go(n, k: Int64); var c, e: array[Int64 range 1..n, Int64 range 0..k] of Int64; begin for var i := low(c) to high(c) do for var j := low(c, 2) to high(c, 2) do c[i, j] := i * 10 + j; e[i, j] := c[i, j]; end; end; writeln(length(c, 1), length(c, 2), high(c, 2), total(c), c = e, same(c, e)); e[n, 0] := 99; writeln(c = e, same(c, e), same(c, {{10, 11}, {20, 21}})); writeln(c[n, k]); end; begin go(2, 1); go(1, 3); go(0, 2); end.",
             "22162truetrue\nfalsefalsetrue\n21\n14346truetrue\nfalsefalsefalse\n13\n0320truetrue\n",
             "trap 100 at 1:608"},
            {"program p; type Mt = array[Int64 range <>, Int64 range <>] of Int64; St = array[Char range <>, Boolean range <>] of String; var a: ^Mt; b: ^St; begin a := new(Mt range 1..2, 5..7); for var i := low(a^) to high(a^) do for var j := low(a^, 2) to high(a^, 2) do a[i, j] := i * j; end; end; writeln(a[2, 7], length(a^, 2), low(a^, 2), a^ = a^); dispose(a); b := new(St range 'x'..'y', false..true); b['y', true] := \"s\" & \"t\"; writeln(b['y', true], length(b['x', false])); dispose(b); writeln(b['x', true]); end.",
             "1435true\nst0\n", "trap 105 at 1:490"},
            {"program p; type Mt = array[Int64 range <>, Int64 range <>] of Int64; function same(a, b: Mt): Boolean; begin return a = b; end; begin writeln(same({{1, 2}, {3, 4}}, {{1, 2}, {3, 4}}), same({{1, 2}}, {{1}, {2}}), same({{1, 2}, {3, 4}}, {{1, 2}, {3, 5}})); end.",
             "truefalsefalse\n", "ok"},
            {"program p; type Mt = array[Int64 range <>, Int64 range <>] of Int64; var a: ^Mt; begin writeln(1); a := new(Mt range 0..4000000000, 0..4000000000); writeln(2); end.",
             "1\n", "trap 7 at 1:105"},
            /* arrays of more indices: by rows, the bounds of each, open
               parameters of two indices */
            {"program p; type Gt = array[Int64 range 1..2, Char range 'a'..'c'] of Int64; const K: Gt = {{1, 2, 3}, {4, 5, 6}}; function twice(x: Gt): Gt; begin var y: Gt := x; for var i := low(y) to high(y) do for var c := low(y, 2) to high(y, 2) do y[i, c] := y[i, c] * 2; end; end; return y; end; procedure bump(var x: Gt); begin x[2, 'b'] := x[2, 'b'] + 100; end; var r: record n: Int32; m: Gt; end; begin r.m := twice(K); bump(r.m); writeln(r.m[1, 'a'], r.m[2, 'b'], r.m[2, 'c'], K[2, 'c'], r.m = twice(K), twice(K)[2, 'a'], length(r.m, 2), length(K)); end.",
             "2110126false832\n", "ok"},
            {"program p; type Mt = array[Int64 range <>, Int64 range <>] of Float64; var h: array[Int64 range 5..7, Int64 range 1..2] of Float64 := {{1.0, 2.0}, {3.0, 4.0}, {5.0, 6.0}}; function sum(m: Mt): Float64; begin var s: Float64 := 0.0; for var i := low(m) to high(m) do for var j := low(m, 2) to high(m, 2) do s := s + m[i, j] * Float64(i - j); end; end; return s; end; procedure scale(var m: Mt; k: Float64); begin for var i := low(m, 1) to high(m, 1) do for var j := low(m, 2) to high(m, 2) do m[i, j] := m[i, j] * k; end; end; writeln(sum(m), low(m, 2), high(m, 2), length(m, 2)); end; begin writeln(sum(h)); scale(h, 2.0); writeln(h[7, 2]); end.",
             "101.0\n202.0122\n12.0\n", "ok"},
            {"program p; var m: array[Int32 range 1..2, Int32 range 0..2] of Int32; i: Int32 := 1; j: Int32 := 3; begin m[i, 0] := 5; writeln(m[i, 0]); writeln(m[i, j]); end.",
             "5\n", "trap 100 at 1:148"},
            {"program p; type Rt = Int32 range 1..3; procedure r(m: array[Int32 range <>, Rt range <>] of Int32); begin writeln(m[low(m), low(m, 2)]); end; procedure q(m: array[Int32 range <>, Int32 range <>] of Int32); begin r(m); end; var a: array[Int32 range 0..1, Int32 range 2..3] of Int32; b: array[Int32 range 0..1, Int32 range 3..4] of Int32; begin a[0, 2] := 9; q(a); q(b); end.",
             "9\n", "trap 101 at 1:213"}, /* arguments by name, evaluated as
                                   written; default values */
            {"program p; var t: String := \"\"; function m(s: String; v: Int32): Int32; begin t := t & s; return v; end; procedure d(x, y: Int32; c: String := \"k\"; w: Int32 := 1); begin writeln(x, y, c, w); end; begin d(1, 2); d(1, 2, w => 3); d(y => 2, x => 1, c => \"r\"); d(w => m(\"w\", 4), x => m(\"x\", 5), y => m(\"y\", 6)); writeln(t); end.",
             "12k1\n12k3\n12r1\n56k4\nwxy\n", "ok"},
            {"program p; type R = record x, y: Int32; end; const K: R = {x: 1; y: 2}; procedure s(a: R := K; b: R := {x: 7; y: 8}; c: String := \"s\"; d: BigInt := 12345678901234567890; e: ^R := nil; f: Float64 := 0.5); begin writeln(a.x, a.y, b.x, b.y, c, d, e = nil, f); end; begin s(); s(b => {x: 3; y: 4}, a => {x: 5; y: 6}); end.",
             "1278s12345678901234567890true0.5\n5634s12345678901234567890true0.5\n",
             "ok"},
            {"program p; procedure g(out r: Int32; k: Int32 := 5); begin r := k * 2; end; var r: Int32; begin g(r); writeln(r); g(k => 4, r => r); writeln(r); end.",
             "10\n8\n", "ok"},
            {"program p; function f(a: Int32; b: Int8 := 100): Int32; begin return a + Int32(b); end; begin writeln(f(1), f(1, b => 27)); end.",
             "10128\n", "ok"},
            {"program p; procedure q(a: Int32 range 1..3 := 2); begin writeln(a); end; var v: Int32 := 4; begin q(); q(a => v); end.",
             "2\n", "trap 101 at 1:104"},
            /* exceptions (§ 3.16, § 7.9): a finally on every way out,
               definite assignment through a handler and a finally, StorageError
               taken by none, halt without finally, a String kept in a slot */
            /* arrays with computed bounds and the temporaries of the heap
               freed when an exception leaves them (D157): no block left */
            {"program p;\n"
             "type ParseError = exception;\n"
             "var rounds: Int32 := 0;\n"
             "\n"
             "procedure Parse(n: Int64);\n"
             "var buf: array[Int64 range 1..n] of String;\n"
             "begin\n"
             "  for var i: Int64 := 1 to n do\n"
             "    buf[i] := \"x\" & str(i);\n"
             "  end;\n"
             "  if n mod 2 = 0 then\n"
             "    raise ParseError with buf[n];\n"
             "  end;\n"
             "  var more: array[Int64 range 1..n] of Int32;\n"
             "  more[1] := 1;\n"
             "  if n = 3 then\n"
             "    var k: Int64 := n + 1;\n"
             "    more[k] := 2;\n"
             "  end;\n"
             "end Parse;\n"
             "\n"
             "function Total(n: Int64): Int64;\n"
             "var a: array[Int64 range 1..n] of Int64;\n"
             "begin\n"
             "  try\n"
             "    a[1] := 5;\n"
             "    return a[1] + n;\n"
             "  finally\n"
             "    rounds := rounds + 1;\n"
             "  end;\n"
             "end Total;\n"
             "\n"
             "begin\n"
             "  for var n: Int64 := 1 to 6 do\n"
             "    try\n"
             "      Parse(n);\n"
             "      writeln(\"ok \", n);\n"
             "    except\n"
             "      when ParseError var e:\n"
             "        writeln(\"parse \", e.message);\n"
             "      when IndexError var e:\n"
             "        writeln(\"index \", n);\n"
             "    end;\n"
             "  end;\n"
             "  writeln(Total(4), \" \", rounds);\n"
             "  for var n: Int64 := 1 to 3 do\n"
             "    var c: array[Int64 range 1..n] of String;\n"
             "    try\n"
             "      c[1] := \"y\";\n"
             "      if n = 2 then\n"
             "        continue;\n"
             "      end;\n"
             "      var d: array[Int64 range 1..n] of String := {else \"z\"};\n"
             "      if n = 3 then\n"
             "        raise ParseError;\n"
             "      end;\n"
             "    except\n"
             "      else\n"
             "        writeln(\"else \", n, \" \", c[1]);\n"
             "    end;\n"
             "  end;\n"
             "end.\n",
             "ok 1\nparse x2\nindex 3\nparse x4\nok 5\nparse x6\n9 1\nelse 3 y\n", "ok"},
            {"program p;\n"
             "type E = exception;\n"
             "var calls: Int32 := 0;\n"
             "function Pick(k: Int64): Int64;\n"
             "begin\n"
             "  calls := calls + 1;\n"
             "  if k > 2 then raise E with \"pick\"; end;\n"
             "  return k;\n"
             "end Pick;\n"
             "\n"
             "function Same(n: Int64): Boolean;\n"
             "var a: array[Int64 range 1..n] of String := {else \"s\"};\n"
             "var b: array[Int64 range 1..n] of String := {else \"s\"};\n"
             "begin\n"
             "  return a = {\"s\", str(Pick(n))};\n"
             "end Same;\n"
             "\n"
             "procedure Fill(n: Int64);\n"
             "var a: array[Int64 range 1..n] of String;\n"
             "begin\n"
             "  a := {else str(Pick(n))};\n"
             "end Fill;\n"
             "\n"
             "procedure Grid(n: Int64);\n"
             "var g: array[Int64 range 1..n, Int64 range 1..2] of Int32;\n"
             "var h: array[Int64 range 1..n, Int64 range 1..2] of Int32;\n"
             "begin\n"
             "  if g = h then\n"
             "    writeln(\"grid same\");\n"
             "  end;\n"
             "end Grid;\n"
             "\n"
             "begin\n"
             "  for var n: Int64 := 2 to 3 do\n"
             "    try\n"
             "      writeln(Same(n));\n"
             "    except\n"
             "      when E var e:\n"
             "        writeln(\"same \", n, \" \", e.message);\n"
             "    end;\n"
             "    try\n"
             "      Fill(n);\n"
             "      writeln(\"filled \", n);\n"
             "    except\n"
             "      when E:\n"
             "        writeln(\"fill \", n);\n"
             "    end;\n"
             "  end;\n"
             "  Grid(2);\n"
             "  writeln(calls);\n"
             "end.\n",
             "false\nfilled 2\nsame 3 pick\nfill 3\ngrid same\n4\n", "ok"},
            {"program p;\n"
             "type E = exception;\n"
             "function F(k: Int32): Int32;\n"
             "begin\n"
             "  try\n"
             "    if k = 1 then\n"
             "      return 10;\n"
             "    end;\n"
             "    for var i: Int32 := 1 to 3 do\n"
             "      try\n"
             "        if i = 2 then continue; end;\n"
             "        if i = 3 then exit; end;\n"
             "      finally\n"
             "        writeln(\"loop \", i);\n"
             "      end;\n"
             "    end;\n"
             "  finally\n"
             "    writeln(\"F \", k);\n"
             "  end;\n"
             "  return k;\n"
             "end F;\n"
             "begin\n"
             "  writeln(F(1));\n"
             "  writeln(F(2));\n"
             "  try\n"
             "    raise E with \"up\";\n"
             "  finally\n"
             "    writeln(\"crossed\");\n"
             "  end;\n"
             "end.\n",
             "F 1\n10\nloop 1\nloop 2\nloop 3\nF 2\n2\ncrossed\n", "trap 1000 at 26:5"},
            {"program p;\n"
             "type\n"
             "  ParseError = exception;\n"
             "  BadDigit = exception(ParseError);\n"
             "\n"
             "function Digit(c: Char): Int32;\n"
             "begin\n"
             "  if c < '0' or c > '9' then\n"
             "    raise BadDigit with \"not a digit: \" & c;\n"
             "  end;\n"
             "  return Int32(ord(c) - ord('0'));\n"
             "end Digit;\n"
             "\n"
             "var n: Int32 := 0;\n"
             "begin\n"
             "  try\n"
             "    n := Digit('7');\n"
             "    writeln(n);\n"
             "    n := Digit('x');\n"
             "    writeln(\"no\");\n"
             "  except\n"
             "    when RangeError, IndexError:\n"
             "      writeln(\"out of range\");\n"
             "    when ParseError var e:\n"
             "      writeln(e.name, \": \", e.message, \" at \", e.position);\n"
             "  finally\n"
             "    writeln(\"done \", n);\n"
             "  end;\n"
             "  try\n"
             "    writeln(10 div (n - 7));\n"
             "  except\n"
             "    when DivisionError var e:\n"
             "      writeln(e.name, \" \", e.message);\n"
             "  end;\n"
             "  raise BadDigit;\n"
             "end.\n",
             "7\nBadDigit: not a digit: x at t.luxia:9:5\ndone 7\nDivisionError division by zero\n", "trap 1001 at 35:3"},
            {"program p;\n"
             "type E = exception;\n"
             "var k: Int32 := 1;\n"
             "begin\n"
             "  var x: Int32;\n"
             "  try\n"
             "    x := 1;\n"
             "    if k = 1 then raise E; end;\n"
             "  except\n"
             "    when E:\n"
             "      writeln(x);\n"
             "  end;\n"
             "end.\n",
             "", "errors L0053@11:15"},
            {"program p;\n"
             "type E = exception;\n"
             "var k: Int32 := 1;\n"
             "begin\n"
             "  var x: Int32;\n"
             "  try\n"
             "    x := 1;\n"
             "  finally\n"
             "    writeln(x);\n"
             "  end;\n"
             "end.\n",
             "", "errors L0053@9:13"},
            {"program p;\n"
             "type E = exception;\n"
             "var k: Int32 := 1;\n"
             "begin\n"
             "  var x, y, z: Int32;\n"
             "  y := 0;\n"
             "  try\n"
             "    x := 1;\n"
             "    y := 5;\n"
             "    if k = 1 then raise E; end;\n"
             "  except\n"
             "    when E:\n"
             "      writeln(\"handler y \", y);\n"
             "      x := 2;\n"
             "  end;\n"
             "  writeln(x, \" \", y);\n"
             "  try\n"
             "    writeln(\"t\");\n"
             "  finally\n"
             "    z := 3;\n"
             "  end;\n"
             "  writeln(z);\n"
             "end.\n",
             "handler y 5\n2 5\nt\n3\n", "ok"},
            {"program p;\n"
             "type E = exception;\n"
             "var k: Int32 := 1;\n"
             "begin\n"
             "  var x: Int32;\n"
             "  try\n"
             "    x := 1;\n"
             "    if k = 1 then raise E; end;\n"
             "  except\n"
             "    when E:\n"
             "      writeln(\"h\");\n"
             "  end;\n"
             "  writeln(x);\n"
             "end.\n",
             "", "errors L0053@13:11"},
            {"program p;\n"
             "var k: Int32 := 0;\n"
             "begin\n"
             "  try\n"
             "    try\n"
             "      raise StorageError with \"full\";\n"
             "    except\n"
             "      else\n"
             "        writeln(\"never\");\n"
             "    end;\n"
             "  finally\n"
             "    writeln(\"never either\");\n"
             "  end;\n"
             "end.\n",
             "", "trap 901 at 6:7"},
            {"program p;\n"
             "begin\n"
             "  try\n"
             "    writeln(\"x\");\n"
             "    halt(3);\n"
             "  finally\n"
             "    writeln(\"no finally\");\n"
             "  end;\n"
             "end.\n",
             "x\n", "halt 3"},
            {"program p;\n"
             "type E = exception;\n"
             "var k: Int32 := 1;\n"
             "begin\n"
             "  var s: String := \"a\";\n"
             "  try\n"
             "    s := s & \"b\";\n"
             "    if k = 1 then raise E with s & \"!\"; end;\n"
             "    s := \"never\";\n"
             "  except\n"
             "    when E var e:\n"
             "      writeln(s, \" \", e.message, \" \", e.name);\n"
             "      s := s & e.position;\n"
             "  end;\n"
             "  writeln(s);\n"
             "end.\n",
             "ab ab! E\nabt.luxia:8:19\n", "ok"},
            /* arrays of more indices assigned whole, computed and made by
               new, of another length a LengthError (§ 7.1) */
            {"program p;\n"
             "type M = array[Int32 range <>, Int32 range <>] of Int32;\n"
             "procedure Rows(n: Int32);\n"
             "var g: array[Int32 range 1..n, Int32 range 1..2] of Int32;\n"
             "var f: array[Int32 range 0..1, Int32 range 5..6] of Int32 := {{1, 2}, {3, 4}};\n"
             "begin\n"
             "  g := f;\n"
             "  writeln(g[1, 1], \" \", g[1, 2], \" \", g[2, 1], \" \", g[2, 2]);\n"
             "end Rows;\n"
             "var a: array[Int32 range 1..2, Int32 range 1..2] of Int32 := {{5, 6}, {7, 8}};\n"
             "begin\n"
             "  Rows(2);\n"
             "  var p := new(M range 1..2, 1..2);\n"
             "  var q := new(M range 0..1, 0..1);\n"
             "  p^ := a;\n"
             "  q^ := p^;\n"
             "  p^ := p^;\n"
             "  writeln(q[0, 0], \" \", q[1, 1], \" \", p[2, 1]);\n"
             "  dispose(p);\n"
             "  dispose(q);\n"
             "  Rows(3);\n"
             "end.\n",
             "1 2 3 4\n5 8 7\n", "trap 108 at 7:3"},
            /* a var parameter of a narrow subtype, bound to a component no
               one assigned: checked where it is read (§ 3.11, D145) */
            {"program p;\n"
             "type Digit = Int32 range 0..9;\n"
             "type Rec = record d: Digit; end;\n"
             "procedure Show(var d: Digit);\n"
             "begin\n"
             "  writeln(d + 1);\n"
             "end Show;\n"
             "procedure Four(var d: Digit);\n"
             "begin\n"
             "  d := 4;\n"
             "  writeln(d);\n"
             "end Four;\n"
             "var full, blank: Rec;\n"
             "var k: Digit := 7;\n"
             "begin\n"
             "  Show(k);\n"
             "  Four(full.d);\n"
             "  Show(full.d);\n"
             "  Show(blank.d);\n"
             "end.\n",
             "8\n4\n5\n", "trap 101 at 6:11"},
            /* a := a of counted Strings: the value retained before the
               target is released (§ 7.1) */
            {"program p;\n"
             "type S = array[Int32 range <>] of String;\n"
             "procedure Same(var a: S);\n"
             "begin\n"
             "  a := a;\n"
             "end Same;\n"
             "procedure Grow(n: Int32);\n"
             "var c: array[Int32 range 1..n] of String;\n"
             "begin\n"
             "  c[1] := str(n);\n"
             "  c[n] := \"a\" & str(n + 1);\n"
             "  c := c;\n"
             "  Same(c);\n"
             "  writeln(c[1], \" \", c[n]);\n"
             "end Grow;\n"
             "var x: array[Int32 range 1..2] of String;\n"
             "begin\n"
             "  x[1] := str(10);\n"
             "  x[2] := \"b\" & str(20);\n"
             "  Same(x);\n"
             "  writeln(x[1], \" \", x[2]);\n"
             "  Grow(3);\n"
             "end.\n",
             "10 b20\n3 a4\n", "ok"},
            /* a jump through a finally that declares its own computed
               array and try: the lists of the jump keep theirs; a variable
               with a shadow ends with its list, no try after it saves it */
            {"program d;\n"
             "var g: Int32 := 1;\n"
             "procedure p0();\n"
             "begin\n"
             "  try\n"
             "    var v16: array[Int32 range g..(g + 3)] of String;\n"
             "    v16[g] := str(g);\n"
             "    return;\n"
             "  finally\n"
             "    repeat\n"
             "      var v29: array[Int32 range g..(g + 2)] of String;\n"
             "      v29[g] := str(g + 1);\n"
             "      writeln(v29[g]);\n"
             "    until g > 0;\n"
             "  end;\n"
             "end;\n"
             "begin p0(); writeln(\"end\"); end.\n",
             "2\nend\n", "ok"},
            {"program m;\n"
             "var g: Int32 := 1;\n"
             "procedure p0(a10: Boolean);\n"
             "begin\n"
             "  try\n"
             "    if a10 then\n"
             "      return;\n"
             "    end;\n"
             "  except\n"
             "    when ShiftError:\n"
             "      return;\n"
             "  finally\n"
             "    var w23: Int32 := 0;\n"
             "    repeat\n"
             "      var v24: array[Int32 range w23..(w23 + 1)] of String;\n"
             "      try\n"
             "        writeln(\"in\");\n"
             "      finally\n"
             "        writeln(\"inner\");\n"
             "      end;\n"
             "      w23 := w23 + 1;\n"
             "    until (w23 >= 2);\n"
             "  end;\n"
             "end;\n"
             "begin p0(true); p0(false); writeln(\"end\"); end.\n",
             "in\ninner\nin\ninner\nin\ninner\nin\ninner\nend\n", "ok"},
            {"program sh;\n"
             "var g: Int32 := 0;\n"
             "begin\n"
             "  try\n"
             "    var v: Int32 := 1;\n"
             "    for var i: Int32 := 1 to 2 do\n"
             "      try\n"
             "        writeln(v div g);\n"
             "      except\n"
             "        when DivisionError:\n"
             "          v := v + 1;\n"
             "      end;\n"
             "    end;\n"
             "    writeln(v);\n"
             "  except\n"
             "    when var e:\n"
             "      writeln(e.name);\n"
             "  end;\n"
             "  try\n"
             "    writeln(3);\n"
             "  except\n"
             "    when var f:\n"
             "      writeln(f.name);\n"
             "  end;\n"
             "end.\n",
             "3\n3\n", "ok"},
};

/* an input that cannot be read: a directory (EISDIR) */
static const char unreadable[] = "";

/* run main on the input in (NULL: none; unreadable: an error in reading);
   what it printed (malloc'd, *len bytes) and how it ended */
static char *run_module_in(limba_module *m, const char *in, size_t inlen,
                           int argc, char **argv, char *end, size_t size,
                           size_t *len, const char *main_file);

static char *run_module(limba_module *m, const char *in, size_t inlen, int argc,
                        char **argv, char *end, size_t size, size_t *len)
{
    return run_module_in(m, in, inlen, argc, argv, end, size, len, NULL);
}

/* as run_module; a place in a file other than main_file (not NULL) says
   its file: "at lib.luxia:3:5" */
static char *run_module_in(limba_module *m, const char *in, size_t inlen,
                           int argc, char **argv, char *end, size_t size,
                           size_t *len, const char *main_file)
{
    /* every run tries the collection of lir_run, before each value made */
    limba_eval_limits lim = {0, 0, argc, argv, NULL, true, 0, true};
    if (in == unreadable)
        lim.in = fopen("tests", "r");
    else if (in && inlen)
        lim.in = fmemopen((void *)in, inlen, "r");
    limba_eval_result r;
    limba_eval(m, "main", &lim, &r);
    if (lim.in)
        fclose(lim.in);
    snprintf(end, size, "ok");
    if (r.status == LIMBA_EVAL_TRAP)
        snprintf(end, size, "trap %lld", (long long)r.code);
    else if (r.status == LIMBA_EVAL_HALT)
        snprintf(end, size, "halt %lld", (long long)r.code);
    else if (r.status != LIMBA_EVAL_OK)
        snprintf(end, size, "status %d", r.status);
    else if (r.live)
        snprintf(end, size, "ok, %zu live", r.live);
    if (r.pos && r.pos <= m->npos) {
        size_t n = strlen(end), fn = 0;
        const char *file = limba_str(m, m->pos[r.pos - 1].file, &fn);
        bool other = main_file && file &&
                     (fn != strlen(main_file) || memcmp(file, main_file, fn));
        snprintf(end + n, size - n, " at %.*s%s%u:%u", other ? (int)fn : 0,
                 other ? file : "", other ? ":" : "", m->pos[r.pos - 1].line,
                 m->pos[r.pos - 1].col);
    }
    char *out = r.out;
    *len = out ? r.outlen : 0;
    r.out = NULL;
    limba_eval_result_free(&r);
    return out;
}

/* each function optimised as the front end completes it, as luxia -O1
   does: the last edit of its SSA and those of the passes applied once */
typedef struct {
    limba_optimizer *z;
    bool bad;
    limba_diag d;
} optctx;

static bool opt_func(void *ctx, limba_module *m, limba_id fid, limba_edit *e)
{
    optctx *c = ctx;
    if (limba_optimizer_func_edit(c->z, m, fid, e, &c->d) != 0)
        c->bad = true;
    return !c->bad;
}

/* compile a Luxia source to a verified module and run it, then compile it
   again optimising each function as it is made (as luxia -O1) and run
   that: both runs must agree (the OPTDIFF net); the output
   may hold any byte, so its length goes to *len when len is not NULL;
   both runs read the input in (NULL: none), with the command line
   argv */
/* the name of the source compile_run compiles, in the places it prints */
static const char *run_name = "t.luxia";

static char *compile_run(const char *src, const char *in, size_t inlen,
                         int argc, char **argv, char *end, size_t size,
                         limba_report *keep, size_t *len)
{
    size_t n1 = 0, n2 = 0;
    limba_source s;
    limba_source_init(&s);
    uint32_t f = limba_source_add(&s, run_name, src, strlen(src));
    limba_report rep;
    limba_report_init(&rep, &s, 'L', 0);
    limba_lx lx;
    limba_lx_init(&lx);
    limba_lx_run(&lx, &s, f, &rep);
    limba_lx_ast t;
    limba_lx_ast_init(&t);
    limba_lx_parse(&t, &lx, &s, &rep);
    limba_lxs sema;
    limba_lxs_init(&sema, &t, &lx, &s, &rep);
    if (rep.errors == 0)
        limba_lxs_check(&sema);
    limba_module *m = rep.errors ? NULL : limba_lxl_program(&sema);
    char *out = NULL;
    if (!m) {
        size_t n = (size_t)snprintf(end, size, "errors");
        for (uint32_t k = 0; k < rep.count && n < size; k++) {
            limba_where w;
            if (!limba_source_where(&s, rep.item[k].loc, &w))
                w.line = w.col = 0;
            n += (size_t)snprintf(end + n, size - n, " L%04u@%u:%u",
                                  rep.item[k].code, w.line, w.col);
        }
    } else {
        limba_diag d = {{0}, 0};
        /* the routines under a handler, as Luxia computes them on the
           tree, are never fewer than Limba's set (D157): else a block of
           the heap would be lost on an exception taken */
        uint32_t narrower = UINT32_MAX;
        for (uint32_t k = 0; k < m->nfuncs && narrower == UINT32_MAX; k++)
            if (limba_module_handled(m, k) &&
                !(k < sema.nfn_handled && sema.fn_handled[k]))
                narrower = k;
        if (limba_verify(m, &d) != 0) {
            snprintf(end, size, "invalid IR: %.200s", d.msg);
        } else if (narrower != UINT32_MAX) {
            size_t fn = 0;
            const char *name = limba_str(m, m->funcs[narrower].name, &fn);
            snprintf(end, size, "under a handler for Limba, not for Luxia: %.*s",
                     (int)fn, name);
        } else {
            out = run_module(m, in, inlen, argc, argv, end, size, &n1);
            char end2[256];
            /* bounds too, which is off by default */
            limba_opt_options on = {false, NULL, NULL, "bounds"};
            optctx oc = {limba_optimizer_new(&on), false, {{0}, 0}};
            limba_module *m2 = limba_lxl_program_each(&sema, opt_func, &oc);
            limba_optimizer_free(oc.z);
            if (!m2 || oc.bad || limba_verify(m2, &d) != 0) {
                snprintf(end, size, "optimiser: %.200s",
                         oc.bad ? oc.d.msg
                         : m2   ? d.msg
                                : "no module");
            } else {
                char *out2 = run_module(m2, in, inlen, argc, argv, end2,
                                        sizeof(end2), &n2);
                if (n1 != n2 || (n1 && memcmp(out, out2, n1)) ||
                    strcmp(end, end2)) {
                    char first[128];
                    snprintf(first, sizeof(first), "%s", end);
                    snprintf(end, size, "OPTDIFF: %.100s / %.100s", first,
                             end2);
                }
                free(out2);
            }
            if (m2)
                limba_module_free(m2);
        }
        limba_module_free(m);
    }
    if (keep && getenv("LIMBA_TEST_VERBOSE"))
        limba_report_print(&rep, stderr);
    limba_lxs_free(&sema);
    limba_lx_ast_free(&t);
    limba_lx_free(&lx);
    limba_report_free(&rep);
    limba_source_free(&s);
    if (len)
        *len = n1;
    return out;
}

/* the globals a program marks const (IR § 3.4, D153): only typed
   constants whose whole value is data, none the C may write, none main
   fills (a BigInt other than 0, a component not constant: D121); the
   names, in the order of the module */
static const struct {
    const char *src, *consts;
} const_cases[] = {
    {"program p; type R = record a: Int32; s: String; end; "
     "A = array[Int32 range 1..3] of R; "
     "const T: A = {{a: 1; s: \"x\"}, else {a: 2; s: \"y\"}}; "
     "var v: A := T; begin writeln(T[2].s, v[1].a); end.",
     "T"},
    /* a BigInt other than 0 is stored by main; 0 is data */
    {"program p; type R = record k: BigInt; n: Int32; end; "
     "const A: R = {k: 5; n: 1}; B: R = {k: 0; n: 2}; "
     "begin writeln(A.n, B.n); end.",
     "B"},
    /* a run of elements with a BigInt other than 0: a loop in main */
    {"program p; type R = record k: BigInt; n: Int32; end; "
     "A = array[Int32 range 1..40] of R; "
     "const C: A = {1: {k: 0; n: 1}, else {k: 7; n: 2}}; "
     "begin writeln(C[2].k); end.",
     ""},
    /* a local constant of data, a routine as a value */
    {"program p; type F = function(x: Int32): Int32; "
     "R = record f: F; n: Int32; end; "
     "function Twice(x: Int32): Int32; begin return 2 * x; end; "
     "procedure q(); const C: R = {f: Twice; n: 4}; begin writeln(C.f(C.n)); "
     "end; begin q(); end.",
     "C"},
    /* C never writes through a parameter in mode in (§ 10.4): a
       constant C reads stays const */
    {"program p; type R = record a, b: Int32; end; "
     "S = record r: R; n: Int32; end; "
     "V = array[Int32 range 1..2] of Int64; pragma convention(c, R); "
     "procedure Put(r: R); external \"libc.so.6\"; "
     "const A: R = {a: 1; b: 2}; B: S = {r: {a: 3; b: 4}; n: 5}; "
     "C: V = {1, 2}; begin Put(A); writeln(B.n, C[1]); end.",
     "A B C"},
    /* an open array of C, in mode in: const too */
    {"program p; type V = array[Int32 range 1..2] of Int32; "
     "W = array[Int32 range 1..2] of Int64; "
     "function Sum(a: array[Int32 range <>] of Int32): Int64; "
     "external \"libc.so.6\"; "
     "const A: V = {1, 2}; B: W = {3, 4}; begin writeln(Sum(A), B[1]); end.",
     "A B"},
    /* a routine of C not reached */
    {"program p; type R = record a, b: Int32; end; pragma convention(c, R); "
     "procedure Put(r: R); external \"libc.so.6\"; "
     "const A: R = {a: 1; b: 2}; begin writeln(A.a); end.",
     "A"},
};

/* the oracle of lx_gen computes the functions of a Float32 as the
   runtime does, by those of f32 (D155): two arguments where the function
   of Float64 rounded again to Float32 is one unit off */
static int test_oracle_f32(void)
{
    int failures = 0;
    static const struct {
        const char *fn;
        double a, b, want, via64;
    } c[] = {
        {"ln", 0x1.2f1fd6p+3, 0, 0x1.1fcbcep+1, 0x1.1fcbd0p+1},
        {"**", 0x1.aca304p+0, 0x1.6cp+3, 0x1.5fcb1ep+8, 0x1.5fcb1cp+8},
    };
    /* x ** n (§ 6.3): past the bound of the type the sign and the parity
       of n are kept, and the value is the pow of double */
    static const struct {
        bool f32;
        double a;
        int64_t n;
    } p[] = {
        {false, -1.0, (INT64_C(1) << 53) + 1},
        {false, -0x1.0000000000001p+0, (INT64_C(1) << 53) + 1},
        {true, -1.0, (INT64_C(1) << 32) + 1},
        {true, -1.0, -(INT64_C(1) << 40) - 1},
        {true, 0x1.000002p+0, (INT64_C(1) << 24) + 1},
        {true, 0x1.000002p+0, INT64_C(1) << 24},
    };
    for (size_t i = 0; i < COUNT(p); i++) {
        double r = limba_lxgen_pown(p[i].f32, p[i].a, p[i].n), want;
        int64_t n = p[i].n, m = n;
        if (p[i].f32 && (n > (INT64_C(1) << 24) || n < -(INT64_C(1) << 24))) {
            if (n > (INT64_C(1) << 32) || n < -(INT64_C(1) << 32))
                m = (n < 0 ? -1 : 1) * ((INT64_C(1) << 32) + (n & 1));
            want = (float)limba_math_pow(p[i].a, (double)m);
        } else if (p[i].f32) {
            want = limba_math_pow_f32((float)p[i].a, (float)n);
        } else {
            double q = limba_math_pow(fabs(p[i].a), (double)n);
            want = signbit(p[i].a) && (n & 1) ? -q : q;
        }
        if (memcmp(&r, &want, sizeof(r))) {
            fprintf(stderr, "test_luxia: oracle %a ** %lld (%s): %a, want %a\n",
                    p[i].a, (long long)n, p[i].f32 ? "Float32" : "Float64", r,
                    want);
            failures++;
        }
    }
    for (size_t i = 0; i < COUNT(c); i++) {
        double r = limba_lxgen_real(c[i].fn, true, c[i].a, c[i].b);
        double r64 = limba_lxgen_real(c[i].fn, false, c[i].a, c[i].b);
        if (r != c[i].want || (double)(float)r64 != c[i].via64) {
            fprintf(stderr,
                    "test_luxia: oracle %s of Float32: %a (want %a), of "
                    "Float64 rounded %a (want %a)\n",
                    c[i].fn, r, c[i].want, (double)(float)r64, c[i].via64);
            failures++;
        }
    }
    return failures;
}

static int test_consts(void)
{
    int failures = 0;
    for (size_t i = 0; i < COUNT(const_cases); i++) {
        const char *src = const_cases[i].src;
        limba_source s;
        limba_source_init(&s);
        uint32_t f = limba_source_add(&s, "t.luxia", src, strlen(src));
        limba_report rep;
        limba_report_init(&rep, &s, 'L', 0);
        limba_lx lx;
        limba_lx_init(&lx);
        limba_lx_run(&lx, &s, f, &rep);
        limba_lx_ast t;
        limba_lx_ast_init(&t);
        limba_lx_parse(&t, &lx, &s, &rep);
        limba_lxs sema;
        limba_lxs_init(&sema, &t, &lx, &s, &rep);
        if (rep.errors == 0)
            limba_lxs_check(&sema);
        limba_module *m = rep.errors ? NULL : limba_lxl_program(&sema);
        char got[256] = "";
        size_t n = 0;
        if (!m)
            snprintf(got, sizeof(got), "errors");
        for (uint32_t g = 0; m && g < m->nglobals; g++) {
            if (!(m->globals[g].flags & LIMBA_SYM_CONST))
                continue;
            size_t len;
            const char *name = limba_str(m, m->globals[g].name, &len);
            n += (size_t)snprintf(got + n, sizeof(got) - n, "%s%.*s",
                                  n ? " " : "", (int)len, name);
        }
        limba_diag d = {{0}, 0};
        if (m && limba_verify(m, &d) != 0)
            snprintf(got, sizeof(got), "invalid IR: %.200s", d.msg);
        if (strcmp(got, const_cases[i].consts)) {
            fprintf(stderr,
                    "test_luxia: const case %zu\n  const    %s\n  expected "
                    "%s\n",
                    i, got, const_cases[i].consts);
            if (getenv("LIMBA_TEST_VERBOSE"))
                limba_report_print(&rep, stderr);
            failures++;
        }
        if (m)
            limba_module_free(m);
        limba_lxs_free(&sema);
        limba_lx_ast_free(&t);
        limba_lx_free(&lx);
        limba_report_free(&rep);
        limba_source_free(&s);
    }
    return failures;
}

static int test_run(void)
{
    int failures = 0;
    for (size_t i = 0; i < sizeof(run_cases) / sizeof(run_cases[0]); i++) {
        const run_case *c = &run_cases[i];
        char end[256];
        limba_report dummy;
        char *out = compile_run(c->src, NULL, 0, 0, NULL, end, sizeof(end),
                                &dummy, NULL);
        const char *o = out ? out : "";
        /* the place of a trap is compared only when the case gives it */
        char *at = strstr(end, " at ");
        if (at && !strstr(c->end, " at "))
            *at = 0;
        if (strcmp(o, c->out) || strcmp(end, c->end)) {
            fprintf(stderr,
                    "test_luxia: run case %zu\n  printed  \"%s\"\n  expected "
                    "\"%s\"\n  ended    %s\n  expected %s\n",
                    i, o, c->out, end, c->end);
            failures++;
        }
        free(out);
    }
    return failures;
}

/* programs that read an input: the source, the input, what they print and
   how they end, as run_cases. readbytes and writebytes (§ 9.1, § 9.2):
   one input for readline and readbytes (a block that ends between CR and
   LF leaves an empty line), read up to its end, which is final; count 0
   reads nothing and checks no bound; one output; the checks of move; 141
   kept for a closed output; an error in reading is the trap IO where the
   read is, never the end */
static const struct {
    const char *src, *in, *out, *end;
} io_cases[] = {
    {"program t;\nvar a: array[Int32 range 1..8] of Byte;\n  s: String;\n  n: Int64;\n  b: Boolean;\nbegin\n  n := readbytes(a, 1, 3);\n  b := readline(s);\n  writeln(n, \" \", b, \" [\", s, \"]\");\n  writebytes(a, 1, 2);\n  writeln();\n  n := readbytes(a, 99, 0);\n  b := readline(s);\n  writeln(s, \" \", b, \" \", n);\n  n := readbytes(a, 2, 7);\n  write(n, \" \");\n  writebytes(a, 2, n);\n  writeln();\n  n := readbytes(a, 1, 8);\n  b := readline(s);\n  writeln(n, \" \", b, \" [\", s, \"]\");\n  writebytes(\"xyz\", 2, 2);\n  writebytes(s, 5, 0);\n  writeln();\nend t.",
     "ab\r\ncd\nefgh", "3 true []\nab\ncd true 0\n4 efgh\n0 false []\nyz\n",
     "ok"},
    {"program t; var a: array[Int32 range 1..8] of Byte; n: Int64; begin var c: Int64 := -1;\n  n := readbytes(a, 1, c);\nend t.",
     "x", "", "trap 101 at 2:8"},
    {"program t; var a: array[Int32 range 1..8] of Byte; n: Int64; begin\n  n := readbytes(a, 6, 4);\nend t.",
     "x", "", "trap 100 at 2:8"},
    {"program t; begin var s: String := \"abc\";\n  writebytes(s, 3, 2);\nend t.",
     "", "", "trap 100 at 2:3"},
    {"program t; begin var s: String := \"abc\";\n  writebytes(s, 0, 1);\nend t.",
     "", "", "trap 100 at 2:3"},
    {"program t; type Bs = array[Int32 range <>] of Byte; begin var p := new(Bs range 1..3); dispose(p);\n  writebytes(p^, 1, 1);\nend t.",
     "", "", "trap 105 at 2:3"},
    {"program t; type Bs = array[Int32 range <>] of Byte; var n: Int64; begin var p := new(Bs range 1..3); dispose(p);\n  n := readbytes(p^, 1, 1);\nend t.",
     "x", "", "trap 105 at 2:8"},
    {"program t; type Bs = array[Int32 range <>] of Byte; var p: ^Bs; n: Int64; begin\n  n := readbytes(p^, 1, 1);\nend t.",
     "x", "", "trap 102 at 2:8"},
    {"program p; var n: Int32 := 141; begin halt(n); end p.", "", "",
     "trap 101"},
    {"program t; var s: String; b: Boolean; begin\n  b := readline(s);\nend t.",
     unreadable, "", "trap 107 at 2:8"},
    {"program t; var a: array[Int32 range 1..8] of Byte; n: Int64; begin\n  n := readbytes(a, 1, 8);\nend t.",
     unreadable, "", "trap 107 at 2:8"},
};

static int test_io(void)
{
    int failures = 0;
    for (size_t i = 0; i < COUNT(io_cases); i++) {
        char end[256];
        limba_report dummy;
        size_t len;
        char *out =
            compile_run(io_cases[i].src, io_cases[i].in, strlen(io_cases[i].in),
                        0, NULL, end, sizeof(end), &dummy, &len);
        char *at = strstr(end, " at ");
        if (at && !strstr(io_cases[i].end, " at "))
            *at = 0;
        if (len != strlen(io_cases[i].out) ||
            (len && memcmp(out, io_cases[i].out, len)) ||
            strcmp(end, io_cases[i].end)) {
            fprintf(stderr,
                    "test_luxia: input case %zu\n  printed  \"%s\"\n  "
                    "expected \"%s\"\n  ended    %s\n  expected %s\n",
                    i, out ? out : "", io_cases[i].out, end, io_cases[i].end);
            failures++;
        }
        free(out);
    }
    return failures;
}

/* the whole of a file, malloc'd and NUL-terminated; NULL if it cannot be
   opened */
static char *slurp(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return NULL;
    char *text = NULL;
    FILE *m = open_memstream(&text, len);
    int c;
    while ((c = fgetc(f)) != EOF)
        fputc(c, m);
    fclose(m);
    fclose(f);
    return text;
}

/* every program of tests/benchmarks is valid Luxia 0 and prints
   the .out of the same name in expected/, reading the .in there as its
   input, if any; so does every program of tests/run that ends well and
   needs no option, no argument and no unit, its input the .in beside
   it: there they run with Meri, here with lir_run, which also sees a
   write into a const global (IR § 3.4, D153) */
static bool exists(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (f)
        fclose(f);
    return f != NULL;
}

static int test_programs(const char *dir, unsigned *count)
{
    bool run = !strcmp(dir, "tests/run");
    int failures = 0;
    DIR *d = opendir(dir);
    if (!d) {
        fprintf(stderr, "test_luxia: %s: cannot open (run from the root)\n",
                dir);
        return 1;
    }
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        size_t n = strlen(e->d_name);
        if (n < 7 || strcmp(e->d_name + n - 6, ".luxia"))
            continue;
        char path[512];
        if (run) {
            bool skip = false;
            static const char *const other[] = {
                "%s/%.*s.opts", "%s/%.*s.args", "%s/expected/%.*s.err",
                "%s/expected/%.*s.status"};
            for (size_t k = 0; k < COUNT(other) && !skip; k++) {
                snprintf(path, sizeof(path), other[k], dir, (int)(n - 6),
                         e->d_name);
                skip = exists(path);
            }
            if (skip)
                continue;
        }
        snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
        size_t len;
        char *text = slurp(path, &len);
        if (!text) {
            failures++;
            continue;
        }
        if (run && strstr(text, "uses ")) {
            free(text);
            continue;
        }
        char *errors;
        check_string(text, &errors);
        if (errors[0]) {
            fprintf(stderr, "test_luxia: %s: %s\n", path, errors);
            failures++;
        }
        size_t elen, inlen = 0;
        snprintf(path, sizeof(path), "%s/expected/%.*s.out", dir, (int)(n - 6),
                 e->d_name);
        char *exp = slurp(path, &elen);
        snprintf(path + strlen(path) - 4, 5, ".in");
        if (run)
            snprintf(path, sizeof(path), "%s/%.*s.in", dir, (int)(n - 6),
                     e->d_name);
        char *in = slurp(path, &inlen);
        if (!exp) {
            fprintf(stderr, "test_luxia: %s: no expected output\n", e->d_name);
            failures++;
        }
        if (exp && !errors[0]) {
            char end[256];
            size_t olen;
            run_name = e->d_name;
            char *out = compile_run(text, in, inlen, 0, NULL, end, sizeof(end),
                                    NULL, &olen);
            run_name = "t.luxia";
            if (strcmp(end, "ok") || olen != elen ||
                (olen && memcmp(out, exp, olen))) {
                fprintf(stderr,
                        "test_luxia: %s: ended %s, printed %zu bytes (%zu "
                        "expected)\n%s\n",
                        e->d_name, end, olen, elen, out ? out : "");
                failures++;
            }
            free(out);
        }
        free(exp);
        free(in);
        (*count)++;
        free(errors);
        free(text);
    }
    closedir(d);
    return failures;
}

static int test_sema(void)
{
    int failures = 0;
    for (size_t i = 0; i < sizeof(sema_cases) / sizeof(sema_cases[0]); i++) {
        char *errors;
        check_string(sema_cases[i].src, &errors);
        if (strcmp(errors, sema_cases[i].errors)) {
            fprintf(stderr,
                    "test_luxia: semantic case %zu\n  errors   %s\n  "
                    "expected %s\n",
                    i, errors, sema_cases[i].errors);
            failures++;
        }
        free(errors);
    }
    return failures;
}

static uint64_t env(const char *name, uint64_t def)
{
    const char *s = getenv(name);
    return s && *s ? strtoull(s, NULL, 0) : def;
}

/* random programs (src/front/gen.c) print what their generator says, and
   end where it says:
     LIMBA_LXGEN_SEEDS  how many seeds (default 200)
     LIMBA_LXGEN_FIRST  the first seed (default 1) */
/* the reader of the unit Lib of a random program */
static int lib_reader(void *ctx, int space, const char *name, const char **text,
                      size_t *len, const char **path)
{
    const limba_lxgen *p = ctx;
    static char where[LIMBA_LXGEN_FILES][32];
    for (unsigned k = 0; k < p->nfile; k++)
        if ((space == LIMBA_LUXIA_STDLIB_UNIT) == p->file[k].library &&
            !strcmp(name, p->file[k].name)) {
            snprintf(where[k], sizeof(where[k]), "%s%s.luxia",
                     p->file[k].library ? "<std>/" : "", p->file[k].name);
            *text = p->file[k].text;
            *len = strlen(p->file[k].text);
            *path = where[k];
            return LIMBA_LUXIA_UNIT_FOUND;
        }
    return LIMBA_LUXIA_UNIT_ABSENT;
}

/* the codes of the warnings and notes of a compilation, after a space
   each */
static void unit_notes(void *ctx, const limba_luxia_diag *d)
{
    char *b = ctx;
    size_t n = strlen(b);
    if (d->severity != LIMBA_LUXIA_ERROR && *d->code && n + 8 < 64)
        snprintf(b + n, 64 - n, " %s", d->code);
}

/* a random program in two files (§ 11), compiled by the front end
   library at -O0 and -O1 and run: what it printed (*len bytes) and how
   it ended, an OPTDIFF if the two runs differ */
static char *run_units(const limba_lxgen *p, char *end, size_t size,
                       size_t *len)
{
    char *out[2] = {NULL, NULL};
    size_t n[2] = {0, 0};
    char ends[2][256];
    for (int level = 0; level < 2; level++) {
        snprintf(ends[level], sizeof(ends[level]), "errors");
        limba_luxia_options o = {0};
        o.verify = true; /* an IR not valid is an error, not a crash */
        o.level = level;
        o.read_unit = lib_reader;
        o.read_ctx = (void *)p;
        limba_luxia_consumer k = {0};
        k.keep_bodies = true;
        char notes[64] = "";
        k.ctx = notes;
        k.diag = unit_notes;
        limba_module *m = NULL;
        limba_luxia_compile_text("prog.luxia", p->src, strlen(p->src), &o, &k,
                                 &m);
        if (m) {
            out[level] =
                run_module_in(m, p->in, p->inlen, p->argc, p->argv, ends[level],
                              sizeof(ends[level]), &n[level], "prog.luxia");
            limba_module_free(m);
        }
        /* only the warnings and notes the generator expects */
        if (strcmp(notes + (*notes == ' '), p->notes))
            snprintf(ends[level], sizeof(ends[level]), "diagnoses '%s'", notes);
    }
    snprintf(end, size, "%s", ends[0]);
    if (n[0] != n[1] || (n[0] && memcmp(out[0], out[1], n[0])) ||
        strcmp(ends[0], ends[1]))
        snprintf(end, size, "OPTDIFF: %.100s / %.100s", ends[0], ends[1]);
    free(out[1]);
    *len = n[0];
    return out[0];
}

static int test_random(void)
{
    uint64_t first = env("LIMBA_LXGEN_FIRST", 1);
    uint64_t count = env("LIMBA_LXGEN_SEEDS", 200);
    unsigned ok = 0, trap[128] = {0}, other = 0, failures = 0;
    size_t bytes = 0;
    for (uint64_t seed = first; seed < first + count; seed++) {
        limba_lxgen p;
        if (!limba_lxgen_make(seed, &p)) {
            other++;
            continue;
        }
        char end[256];
        size_t olen;
        char *out = compile_run(p.src, p.in, p.inlen, p.argc, p.argv, end,
                                sizeof(end), NULL, &olen);
        if (strcmp(end, p.end) || olen != p.outlen ||
            (olen && memcmp(out, p.out, olen))) {
            size_t k = 0;
            while (k < olen && k < p.outlen && out[k] == p.out[k])
                k++;
            fprintf(stderr,
                    "test_luxia: random seed %llu: ended %s, expected %s; "
                    "output differs at byte %zu of %zu (%zu expected); "
                    "tools/lx_gen %llu\n",
                    (unsigned long long)seed, end, p.end, k, olen, p.outlen,
                    (unsigned long long)seed);
            failures++;
        }
        /* the same program with its routines that name nothing of it in
           the unit Lib */
        limba_lxgen q;
        if (limba_lxgen_make_units(seed, &q)) {
            char *uo = run_units(&q, end, sizeof(end), &olen);
            if (strcmp(end, q.end) || olen != q.outlen ||
                (olen && memcmp(uo, q.out, olen))) {
                size_t k = 0;
                while (k < olen && k < q.outlen && uo[k] == q.out[k])
                    k++;
                fprintf(stderr,
                        "test_luxia: random seed %llu with a unit: ended %s, "
                        "expected %s; output differs at byte %zu of %zu (%zu "
                        "expected); tools/lx_gen -d DIR %llu\n",
                        (unsigned long long)seed, end, q.end, k, olen, q.outlen,
                        (unsigned long long)seed);
                failures++;
            }
            free(uo);
            limba_lxgen_free(&q);
        }
        unsigned code;
        if (!strncmp(p.end, "ok", 2))
            ok++;
        else if (sscanf(p.end, "trap %u", &code) == 1 && code < 128)
            trap[code]++;
        bytes += p.outlen;
        free(out);
        limba_lxgen_free(&p);
    }
    printf("test_luxia: %llu random programs from %llu: %u ended, trapped "
           "%u overflow, %u division, %u index, %u range, %u nil, %u "
           "conversion, %u shift; %u over the limits; %zu bytes printed, %u "
           "failures\n",
           (unsigned long long)count, (unsigned long long)first, ok, trap[6],
           trap[11], trap[100], trap[101], trap[102], trap[103], trap[104],
           other, bytes, failures);
    return (int)failures;
}

/* every program of tests/ffi calls C (§ 8.5): valid Luxia 0, its
   IR valid, for x86_64-linux (the reference interpreter does not call C:
   a back end runs them with probe.c and compares expected/) */
/* the IR of the program at path for platform target (LXS_*), NULL with
   the errors reported */
static limba_module *ffi_module(const char *path, unsigned target)
{
    size_t len;
    char *text = slurp(path, &len);
    if (!text)
        return NULL;
    limba_source s;
    limba_source_init(&s);
    uint32_t f = limba_source_add(&s, "t.luxia", text, len);
    limba_report rep;
    limba_report_init(&rep, &s, 'L', 0);
    limba_lx lx;
    limba_lx_init(&lx);
    limba_lx_run(&lx, &s, f, &rep);
    limba_lx_ast t;
    limba_lx_ast_init(&t);
    limba_lx_parse(&t, &lx, &s, &rep);
    limba_lxs sema;
    limba_lxs_init(&sema, &t, &lx, &s, &rep);
    sema.target = target;
    if (rep.errors == 0)
        limba_lxs_check(&sema);
    limba_module *m = rep.errors ? NULL : limba_lxl_program(&sema);
    if (rep.errors && getenv("LIMBA_TEST_VERBOSE"))
        limba_report_print(&rep, stderr);
    limba_lxs_free(&sema);
    limba_lx_ast_free(&t);
    limba_lx_free(&lx);
    limba_report_free(&rep);
    limba_source_free(&s);
    free(text);
    return m;
}

/* the name of the target of m is want */
static bool target_is(const limba_module *m, const char *want)
{
    size_t n = 0;
    const char *s = m->target != LIMBA_NONE ? limba_str(m, m->target, &n) : "";
    return n == strlen(want) && !memcmp(s, want, n);
}

/* every program of tests/ffi calls C (§ 8.5): valid Luxia 0, its
   IR valid, for x86_64-linux (the reference interpreter does not call C:
   a back end runs them with probe.c and compares expected/); probes.luxia
   for x86_64-windows too, where C's long is 32 bits */
static int test_ffi(unsigned *count)
{
    static const char dir[] = "tests/ffi";
    int failures = 0;
    DIR *d = opendir(dir);
    if (!d) {
        fprintf(stderr, "test_luxia: %s: cannot open\n", dir);
        return 1;
    }
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        size_t n = strlen(e->d_name);
        if (n < 7 || strcmp(e->d_name + n - 6, ".luxia"))
            continue;
        char path[512];
        snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
        limba_module *m = ffi_module(path, LXS_X86_64_LINUX);
        limba_diag dg = {{0}, 0};
        if (!m || limba_verify(m, &dg) != 0 || m->nexterns == 0 ||
            !target_is(m, "x86_64-linux")) {
            fprintf(stderr, "test_luxia: %s: %s\n", path,
                    m ? (dg.msg[0] ? dg.msg : "no extern, or no target")
                      : "compile errors");
            failures++;
        }
        (*count)++;
        limba_module_free(m);
    }
    closedir(d);
    /* the extensions C wants: unsigned char zext, signed sext, _Bool
       none */
    limba_module *x = ffi_module("tests/ffi/probes.luxia", LXS_X86_64_LINUX);
    unsigned seen = 0;
    for (uint32_t i = 0; x && i < x->nexterns; i++) {
        size_t k;
        const char *nm = limba_str(x, x->externs[i].name, &k);
        const limba_type *ft = &x->types[x->externs[i].type];
        uint32_t p0 = ft->count ? x->members[ft->first].offset : 0;
        if (k == 8 && !memcmp(nm, "NextByte", 8))
            seen += p0 == LIMBA_EXT_ZEXT && ft->rext == LIMBA_EXT_ZEXT;
        else if (k == 4 && !memcmp(nm, "Sub8", 4))
            seen += p0 == LIMBA_EXT_SEXT && ft->rext == LIMBA_EXT_SEXT;
        else if (k == 4 && !memcmp(nm, "Even", 4))
            seen += p0 == LIMBA_EXT_NONE && ft->rext == LIMBA_EXT_NONE;
    }
    if (seen != 3) {
        fprintf(stderr, "test_luxia: probes.luxia: the extensions of the "
                        "narrow integers are wrong\n");
        failures++;
    }
    limba_module_free(x);
    /* long of Win64: 32 bits */
    limba_module *w = ffi_module("tests/ffi/probes.luxia", LXS_X86_64_WINDOWS);
    bool ok = w && target_is(w, "x86_64-windows");
    for (uint32_t i = 0; ok && i < w->nexterns; i++) {
        size_t k;
        const char *nm = limba_str(w, w->externs[i].name, &k);
        const limba_type *ft = &w->types[w->externs[i].type];
        if (k == 3 && !memcmp(nm, "Inc", 3))
            ok = ft->elem == LIMBA_T_I32 &&
                 w->members[ft->first].type == LIMBA_T_I32;
    }
    if (!ok) {
        fprintf(stderr, "test_luxia: probes.luxia for x86_64-windows: long "
                        "is not 32 bits, or no target\n");
        failures++;
    }
    limba_module_free(w);
    return failures;
}

/* ---- units (specification § 11) ---- */

static char *slurp(const char *path, size_t *len);

/* the files of a program: the first is compiled, the others read by the
   reader of the front end; a name std/x.luxia is in the space of the
   standard library */
typedef struct {
    const char *name, *text;
} unit_src;

typedef struct {
    unit_src f[6];
    const char *out;   /* what it prints */
    const char *end;   /* how it ends, as run_cases; "errors" if none */
    const char *diags; /* the errors and warnings (w:), code@file:line:col */
} unit_case;

static const unit_case unit_cases[] = {
    /* a unit cannot take a name of the language, in the space of the
       program or in that of the library (§ 11.3, D163) */
    {{{"p.luxia", "program P; uses Length; begin end."},
      {"length.luxia", "unit Length; interface implementation end Length."}},
     "",
     "errors",
     "L0072@length.luxia:1:6 w:L0077@p.luxia:1:17"},
    {{{"p.luxia", "program P; uses Sqrt; begin end."},
      {"std/sqrt.luxia", "unit Sqrt; interface implementation end Sqrt."}},
     "",
     "errors",
     "L0072@std/sqrt.luxia:1:6 w:L0077@p.luxia:1:17"},
    /* the unit of Delphi: an interface, an implementation, an
       initialisation; names direct or qualified, in types too; the units
       a unit uses initialised before it */
    {{{"orbits.luxia",
       "program Orbits;\nuses Geometry;\nvar a, b: Vector; c: "
       "Geometry.Vector;\nbegin\n  a.x := 0.0; a.y := 0.0; a.z := 0.0;\n  "
       "b.x := 3.0; b.y := 4.0; b.z := 0.0; c := b;\n  writeln(Distance(a, "
       "b), \" \", Geometry.Distance(c, a), \" \", Geometry.calls);\nend "
       "Orbits."},
      {"geometry.luxia",
       "unit Geometry;\ninterface\nuses Text;\ntype\n  Vector = record x, y, "
       "z: Float64; end;\nvar\n  calls: Int64 := 0;\nfunction Distance(a, b: "
       "Vector): Float64;\nimplementation\nfunction Square(x: Float64): "
       "Float64;\nbegin\n  return x * x;\nend;\nfunction Distance(a, b: "
       "Vector): Float64;\nbegin\n  Geometry.calls := calls + 1;\n  return "
       "sqrt(Square(a.x - b.x) + Square(a.y - b.y) + Square(a.z - "
       "b.z));\nend Distance;\nbegin\n  writeln(Text.Banner(\"geometry\"));\nend "
       "Geometry."},
      {"text.luxia",
       "unit Text;\ninterface\nfunction Banner(s: String): "
       "String;\nimplementation\nfunction Banner(s: String): String;\nbegin\n  "
       "return \"[\" & s & \"]\";\nend Banner;\nbegin\n  writeln(\"text\");\nend "
       "Text."}},
     "text\n[geometry]\n5.0 5.0 2\n",
     "ok",
     ""},
    /* a name two units give, written directly: an error where it is used,
       never decided by the order of the uses */
    {{{"p.luxia", "program P;\nuses A, B;\nbegin\n  writeln(Twice(3), \" \", "
                  "A.Twice(1));\nend."},
      {"a.luxia", "unit A;\ninterface\nfunction Twice(n: Int64): "
                  "Int64;\nimplementation\nfunction Twice(n: Int64): Int64; "
                  "begin return 2 * n; end;\nend A."},
      {"b.luxia", "unit B;\ninterface\nfunction Twice(n: Int64): "
                  "Int64;\nimplementation\nfunction Twice(n: Int64): Int64; "
                  "begin return n + n; end;\nend B."}},
     "",
     "errors",
     "L0070@p.luxia:4:11"},
    /* the file hides a unit, with a warning; pragma hides(Unit.Name)
       says it is meant, one that hides nothing is a warning; a variable
       of an interface is read only outside its unit */
    {{{"p.luxia",
       "program P;\nuses A;\nvar shared: Int32 := 5;\nvar "
       "seen: Int32 := 1;\npragma hides(A.seen);\npragma "
       "hides(A.Twice);\nbegin\n  writeln(shared, A.shared, seen);\n  "
       "A.shared := 4;\nend."},
      {"a.luxia",
       "unit A;\ninterface\nvar shared, seen: Int64 := "
       "1;\nfunction Twice(n: Int64): Int64;\nimplementation\nfunction "
       "Twice(n: Int64): Int64; begin return 2 * n; end;\nend A."}},
     "",
     "errors",
     "L0074@p.luxia:9:5 w:L0071@p.luxia:3:5 w:L0078@p.luxia:6:16"},
    /* a declaration of the interface hides a name of a unit used only by
       the implementation, where both are seen: a warning, or the pragma */
    {{{"p.luxia", "program P; uses A, B; begin writeln(A.n, B.n); end."},
      {"a.luxia", "unit A;\ninterface\nvar n: Int64 := 1;\nimplementation\n"
                  "uses B;\nbegin\n  n := B.n + 1;\nend A."},
      {"b.luxia", "unit B;\ninterface\nvar n: Int64 := 5;\npragma "
                  "hides(A.n);\nimplementation\nuses A;\nend B."}},
     "65\n",
     "ok",
     "w:L0071@a.luxia:3:5"},
    /* the heading of a body conforms to the interface: names textual,
       types semantic (Geometry.Vector is Vector); a heading without its
       body */
    {{{"p.luxia", "program P; uses C; var z: Int64 := 0; begin writeln(F(1, "
                  "z)); end."},
      {"c.luxia",
       "unit C;\ninterface\ntype T = Int32 range 1..9;\nfunction F(a: T; var "
       "b: Int64): Int32;\nfunction H(a: T): Int32;\nprocedure "
       "G();\nimplementation\ntype U = T;\nfunction F(x: T; var b: Int64): "
       "Int32; begin return x; end;\nfunction H(a: U): Int32; begin return "
       "C.H(a); end;\nend C."}},
     "",
     "errors",
     "L0069@c.luxia:9:10 n:@c.luxia:4:1 L0068@c.luxia:6:11"},
    /* interfaces that use each other: an error; through an
       implementation: allowed, the order computed from what the
       initialisations read and write (here N reads M.v, so M first,
       whatever the order of the uses) */
    {{{"p.luxia", "program P; uses X; begin writeln(FX()); end."},
      {"x.luxia", "unit X;\ninterface\nuses Y;\nfunction FX(): "
                  "Int64;\nimplementation\nfunction FX(): Int64; begin return "
                  "Y.k; end;\nend X."},
      {"y.luxia", "unit Y;\ninterface\nuses X;\nconst k = "
                  "1;\nimplementation\nend Y."}},
     "",
     "errors",
     "L0066@y.luxia:3:6"},
    {{{"p.luxia", "program P; uses N, M; begin writeln(M.v, \" \", N.w); end."},
      {"m.luxia", "unit M;\ninterface\nvar v: Int64;\nfunction Twice(): "
                  "Int64;\nimplementation\nuses N;\nfunction Twice(): Int64; "
                  "begin return 2 * N.w; end;\nbegin\n  v := 20;\nend M."},
      {"n.luxia", "unit N;\ninterface\nvar w: Int64;\nimplementation\nuses "
                  "M;\nbegin\n  w := M.v + 1;\nend N."}},
     "20 21\n",
     "ok",
     ""},
    /* initialisations that need each other, through a branch that never
       runs: an error that shows the chain */
    {{{"p.luxia", "program P; uses M, N; begin writeln(M.v, \" \", N.w); "
                  "end."},
      {"m.luxia", "unit M;\ninterface\nvar v: Int64;\nimplementation\nuses "
                  "N;\nbegin\n  if N.w > 100 then v := 0; end;\n  v := 1;\nend "
                  "M."},
      {"n.luxia", "unit N;\ninterface\nvar w: Int64;\nimplementation\nuses "
                  "M;\nbegin\n  w := M.v + 1;\nend N."}},
     "",
     "errors",
     "L0076@m.luxia:1:6"},
    /* a variable ready at once (a constant scalar, not written by its
       unit) orders nothing: R reads S.k before S is initialised */
    {{{"p.luxia", "program P; uses R; begin writeln(R.rv); end."},
      {"r.luxia", "unit R;\ninterface\nvar rv: Int64;\nimplementation\nuses "
                  "S;\nbegin\n  rv := S.k + 1;\nend R."},
      {"s.luxia", "unit S;\ninterface\nvar k: Int64 := 41;\nvar t: "
                  "Int64;\nimplementation\nuses R;\nbegin\n  t := R.rv;\nend "
                  "S."}},
     "42\n",
     "ok",
     ""},
    /* a table of constants is ready at once (§ 11.5): R reads S.table
       before S is initialised; written by its unit, it orders */
    {{{"p.luxia", "program P; uses R; begin writeln(R.rv); end."},
      {"r.luxia", "unit R;\ninterface\nvar rv: Int64;\nimplementation\nuses "
                  "S;\nbegin\n  rv := S.table[2] + 1;\nend R."},
      {"s.luxia", "unit S;\ninterface\nvar table: array[Int32 range 1..3] of "
                  "Int64 := {40, 41, 42};\nvar t: Int64;\nimplementation\nuses "
                  "R;\nbegin\n  t := R.rv;\nend S."}},
     "42\n",
     "ok",
     ""},
    {{{"p.luxia", "program P; uses R; begin writeln(R.rv); end."},
      {"r.luxia", "unit R;\ninterface\nvar rv: Int64;\nimplementation\nuses "
                  "S;\nbegin\n  rv := S.table[2] + 1;\nend R."},
      {"s.luxia", "unit S;\ninterface\nvar table: array[Int32 range 1..3] of "
                  "Int64 := {40, 41, 42};\nvar t: Int64;\nimplementation\nuses "
                  "R;\nbegin\n  t := R.rv;\n  table[1] := 0;\nend S."}},
     "",
     "errors",
     "L0076@r.luxia:1:6"},
    /* files: not found, named as another unit, a program */
    {{{"p.luxia", "program P; uses Nowhere, Wrong, Q; begin end."},
      {"wrong.luxia", "unit Other; interface implementation end Other."},
      {"q.luxia", "program Q; begin end."}},
     "",
     "errors",
     "L0064@p.luxia:1:17 L0065@wrong.luxia:1:1 L0065@p.luxia:1:33"},
    /* the case rule for units; the name of a unit used is not declared
       in the file; no return in an initialisation; a unit used and never
       named */
    {{{"p.luxia", "program P; uses q, B; var Q: Int32; begin writeln(q.qa); "
                  "end."},
      {"q.luxia", "unit Q;\ninterface\nvar qa: Int64;\nimplementation\nuses "
                  "B;\nvar B: Int32;\nbegin\n  return;\nend Q."},
      {"b.luxia", "unit B; interface implementation end B."}},
     "",
     "errors",
     "L0022@p.luxia:1:17 L0022@p.luxia:1:51 L0072@p.luxia:1:27 "
     "L0072@q.luxia:6:5 L0075@q.luxia:8:3 w:L0077@p.luxia:1:20 "
     "w:L0077@q.luxia:5:6"},
    /* two spaces: the program's Strings and the library's are two units;
       a library unit sees only the library; a name of a unit of the
       program hides one of the library, with a warning on the direct use
       */
    {{{"p.luxia", "program P; uses Strings, Text;\nbegin\n  writeln(Name(), "
                  "\" \", Text.Upper(), \" \", Kind());\nend."},
      {"strings.luxia", "unit Strings; interface function Name(): String; "
                        "function Kind(): String; implementation function "
                        "Name(): String; begin return \"mine\"; end; function "
                        "Kind(): String; begin return \"program\"; end; end "
                        "Strings."},
      {"std/text.luxia", "unit Text; interface function Upper(): String; "
                         "function Kind(): String; implementation uses "
                         "Strings; function Upper(): String; begin return "
                         "Strings.Name(); end; function Kind(): String; begin "
                         "return \"library\"; end; end Text."},
      {"std/strings.luxia", "unit Strings; interface function Name(): "
                            "String; implementation function Name(): String; "
                            "begin return \"library's\"; end; end Strings."}},
     "mine library's program\n",
     "ok",
     "n:L0080@p.luxia:1:17 w:L0071@p.luxia:3:43"},
    /* a used unit exports a name equal to another used unit: the
       qualifier is the unit, the name alone the variable (§ 11.3); a
       unit of the library uses one the program does not */
    {{{"p.luxia", "program P;\nuses Strings, Text;\nbegin\n  "
                  "writeln(Text.Upper(), \" \", Text, \" \", "
                  "Strings.Text);\nend."},
      {"strings.luxia", "unit Strings; interface var Text: Int64 := 5; "
                        "implementation end Strings."},
      {"std/text.luxia", "unit Text; interface function Upper(): String; "
                         "implementation uses Base; function Upper(): "
                         "String; begin return Base.Word(); end; end Text."},
      {"std/base.luxia", "unit Base; interface function Word(): String; "
                         "implementation function Word(): String; begin "
                         "return \"base\"; end; end Base."}},
     "base 5 5\n",
     "ok",
     ""},
    /* under the program's restrictions(no_external) the library may
       declare routines of C, but none may be reached */
    {{{"p.luxia",
       "program P;\nuses Net;\npragma "
       "restrictions(no_external);\nbegin\n  writeln(Net.Open());\nend."},
      {"std/net.luxia",
       "unit Net;\ninterface\nfunction Open(): Int64;\nfunction Quiet(): "
       "Int64;\nimplementation\nfunction Connect(n: CInt): CInt; external "
       "\"c\" name \"abs\";\nfunction Open(): Int64; begin return "
       "Int64(Connect(CInt(-3))); end;\nfunction Quiet(): Int64; begin return "
       "0; end;\nend Net."}},
     "",
     "errors",
     "L0079@p.luxia:5:15"},
    /* the variables of a unit have bounds known in advance (§ 3.7) */
    {{{"p.luxia", "program P; uses V; begin end."},
      {"v.luxia", "unit V;\ninterface\nvar n: Int32 := 3;\nvar a: "
                  "array[Int32 range 1..n] of Int32;\nimplementation\nend V."}},
     "",
     "errors",
     "L0051@v.luxia:4:14 w:L0077@p.luxia:1:17"},
    /* a comparison reads its operands where it is: the only order
       between two units (§ 11.5, § 6.2) */
    {{{"p.luxia", "program P; uses A, B; begin writeln(B.Seen()); end."},
      {"a.luxia",
       "unit A; interface type R = record x: Int32; end; var G: R; implementation uses B; begin G := {x: 1}; end A."},
      {"b.luxia",
       "unit B; interface function Seen(): Boolean; implementation uses A; var H: A.R; s: Boolean; function Seen(): Boolean; begin return s; end; begin H := {x: 1}; s := A.G = H; end B."}},
     "true\n",
     "ok",
     "w:L0077@p.luxia:1:17 w:L0077@a.luxia:1:80"},
    /* default values across a unit: the body repeats the one of the
       interface (the same constant, an aggregate too), arguments by name
       from another file */
    {{{"p.luxia", "program P;\nuses G;\nbegin\n  writeln(Scale(4), \" \", "
                  "Scale(k => 3, x => 2));\n  Show();\nend P."},
      {"g.luxia",
       "unit G;\ninterface\ntype R = record a, b: Int32; end;\nfunction "
       "Scale(x: Int32; k: Int32 := 2): Int32;\nprocedure Show(r: R := {a: "
       "1; b: 2});\nimplementation\nfunction Scale(x: Int32; k: Int32 := 2): "
       "Int32; begin return x * k; end;\nprocedure Show(r: R := {a: 1; b: "
       "2}); begin writeln(r.a, r.b); end;\nend G."}},
     "8 6\n12\n",
     "ok",
     ""},
    /* a default value of the body other than the interface's, or missing */
    {{{"p.luxia", "program P; uses G; begin writeln(F(1)); end."},
      {"g.luxia", "unit G;\ninterface\nfunction F(x: Int32; k: Int32 := "
                  "2): Int32;\nfunction H(x: Int32 := 1): Int32;\n"
                  "implementation\nfunction F(x: Int32; k: Int32 := 3): "
                  "Int32; begin return x; end;\nfunction H(x: Int32): Int32; "
                  "begin return x; end;\nend G."}},
     "",
     "errors",
     "L0069@g.luxia:6:10 n:@g.luxia:3:1 L0069@g.luxia:7:10 n:@g.luxia:4:1"},
    /* overloading across units (§ 8.8, § 11.3): one name from units of one
       level and from the file; qualified, the routines of that unit; a
       routine of an implementation seen only there; bodies found by
       their parameters */
    {{{"p.luxia",
       "program P;\nuses Ua, Ub;\nfunction Up(n: Int64): Int64; overload;\nbegin\n  return n + 1;\nend Up;\nbegin\n  writeln(Up('x'), \" \", Up(\"s\"), \" \", Up(Int64(4)), \" \", Ub.Up(\"t\"), \" \", Twice(Int32(3)), \" \", Twice(1.5));\nend."},
      {"ua.luxia",
       "unit Ua;\ninterface\nfunction Up(c: Char): Char; overload;\nfunction Twice(a: Int32): Int32; overload;\nfunction Twice(a: Float64): Float64; overload;\nimplementation\nfunction Twice(a: Float64): Float64; overload;\nbegin\n  return a * 2.0;\nend Twice;\nfunction Twice(a: Int32): Int32; overload;\nbegin\n  return Twice(\"x\", a);\nend Twice;\nfunction Twice(s: String; a: Int32): Int32; overload;\nbegin\n  return a + a;\nend Twice;\nfunction Up(c: Char): Char; overload;\nbegin\n  return 'A';\nend Up;\nend Ua."},
      {"ub.luxia",
       "unit Ub;\ninterface\nfunction Up(s: String): String; overload;\nimplementation\nfunction Up(s: String): String; overload;\nbegin\n  return \"UP\" & s;\nend Up;\nend Ub."}},
     "A UPs 5 UPt 6 3.0\n",
     "ok",
     ""},
    /* the same parameters from two units: ambiguous where used; a
       routine of an implementation is not seen outside; a routine of the
       file with the parameters of one of a unit hides it, with a warning */
    {{{"p.luxia",
       "program P;\nuses Ua, Ub;\nfunction Same(x: Int64): Int64; overload;\nbegin\n  return x;\nend Same;\nbegin\n  writeln(Same(Int32(1)));\n  writeln(Twice(\"x\", Int32(1)));\nend."},
      {"ua.luxia",
       "unit Ua;\ninterface\nfunction Same(x: Int32): Int32; overload;\nfunction Twice(a: Int32): Int32; overload;\nimplementation\nfunction Same(x: Int32): Int32; overload;\nbegin\n  return 2;\nend Same;\nfunction Twice(a: Int32): Int32; overload;\nbegin\n  return a;\nend Twice;\nfunction Twice(s: String; a: Int32): Int32; overload;\nbegin\n  return a;\nend Twice;\nend Ua."},
      {"ub.luxia",
       "unit Ub;\ninterface\nfunction Same(x: Int32): Int32; overload;\nfunction Same(x: Int64): Int64; overload;\nimplementation\nfunction Same(x: Int32): Int32; overload;\nbegin\n  return 3;\nend Same;\nfunction Same(x: Int64): Int64; overload;\nbegin\n  return 4;\nend Same;\nend Ub."}},
     "",
     "errors",
     "L0096@p.luxia:8:11 n:@ua.luxia:3:10 n:@ub.luxia:3:10 L0035@p.luxia:9:11 L0027@p.luxia:9:17 w:L0071@p.luxia:3:10"},
    /* a heading without its body, named by its parameters; a body with
       overload for a heading without it */
    {{{"p.luxia",
       "program P;\nuses Ua;\nbegin\n  writeln(F(Int32(1)));\nend."},
      {"ua.luxia",
       "unit Ua;\ninterface\nfunction F(a: Int32): Int32; overload;\nfunction F(a: Float64): Float64; overload;\nfunction G(a: Int32): Int32;\nimplementation\nfunction F(a: Int32): Int32; overload;\nbegin\n  return a;\nend F;\nfunction G(a: Int32): Int32; overload;\nbegin\n  return a;\nend G;\nend Ua."}},
     "",
     "errors",
     "L0069@ua.luxia:11:10 n:@ua.luxia:5:1 L0068@ua.luxia:4:10"},
    /* a routine of the file with the parameters of one of a unit hides
       it, said with pragma hides; the others of the unit join it */
    {{{"p.luxia",
       "program P;\nuses Ua;\npragma hides(Ua.Up);\nfunction Up(c: Char): Char; overload;\nbegin\n  return 'p';\nend Up;\nbegin\n  writeln(Up('x'), \" \", Up(\"s\"), \" \", Ua.Up('x'));\nend."},
      {"ua.luxia",
       "unit Ua;\ninterface\nfunction Up(c: Char): Char; overload;\nfunction Up(s: String): String; overload;\nimplementation\nfunction Up(c: Char): Char; overload;\nbegin\n  return 'A';\nend Up;\nfunction Up(s: String): String; overload;\nbegin\n  return \"UP\";\nend Up;\nend Ua."}},
     "p UP A\n",
     "ok",
     ""},
    /* operators of a unit: in its interface, their bodies found by their
       parameters; they hold where the values are, in a file that does not
       use the unit; <> is not of the = defined */
    {{{"p.luxia",
       "program P;\nuses Ub;\nbegin\n  writeln(Ub.Sum(Ub.Make(1) + Ub.Make(2)), \" \", Ub.Make(3) = Ub.Make(3), \" \", Ub.Make(3) <> Ub.Make(4));\nend.\n"},
      {"ua.luxia",
       "unit Ua;\ninterface\ntype\n  Vec = record x, y: Int32; end;\nfunction \"+\"(a, b: Vec): Vec;\nfunction \"=\"(a, b: Vec): Boolean;\nimplementation\nfunction \"=\"(a, b: Vec): Boolean;\nbegin\n  return a.x = b.x;\nend \"=\";\nfunction \"+\"(a, b: Vec): Vec;\nbegin\n  return {x: a.x + b.x; y: a.y + b.y};\nend \"+\";\nend Ua.\n"},
      {"ub.luxia",
       "unit Ub;\ninterface\nuses Ua;\nfunction Make(n: Int32): Vec;\nfunction Sum(v: Vec): Int32;\nimplementation\nfunction Make(n: Int32): Vec;\nbegin\n  return {x: n; y: n * 10};\nend Make;\nfunction Sum(v: Vec): Int32;\nbegin\n  return v.x + v.y;\nend Sum;\nend Ub.\n"}},
     "33 true true\n",
     "ok",
     ""},
    /* an operator away from the type of its operands: in the
       implementation, for a type of the interface */
    {{{"p.luxia",
       "program P;\nuses Ua;\nvar a: Vec;\nbegin\n  a.x := 1;\n  writeln(a.x);\nend.\n"},
      {"ua.luxia",
       "unit Ua;\ninterface\ntype\n  Vec = record x: Int32; end;\nimplementation\nfunction \"-\"(a: Vec): Vec;\nbegin\n  return a;\nend \"-\";\nend Ua.\n"}},
     "",
     "errors",
     "L0098@ua.luxia:6:10"},
    /* a str of a unit writes its values in a file that does not use it */
    {{{"p.luxia",
       "program P;\nuses Ub;\nbegin\n  writeln(Ub.Make(1), \" \", str(Ub.Make(2)));\nend.\n"},
      {"ua.luxia",
       "unit Ua;\ninterface\ntype\n  Vec = record x, y: Int32; end;\nfunction str(v: Vec): String; overload;\nimplementation\nfunction str(v: Vec): String; overload;\nbegin\n  return \"<\" & str(v.x) & \",\" & str(v.y) & \">\";\nend str;\nend Ua.\n"},
      {"ub.luxia",
       "unit Ub;\ninterface\nuses Ua;\nfunction Make(n: Int32): Vec;\nimplementation\nfunction Make(n: Int32): Vec;\nbegin\n  return {x: n; y: -n};\nend Make;\nend Ub.\n"}},
     "<1,-1> <2,-2>\n",
     "ok",
     ""},    /* routines nested in a routine of an implementation (§ 8.9): one with
       overload joins the routine of a unit its file uses; those of a
       routine no initialisation reaches are checked too */
    {{{"p.luxia",
       "program P;\nuses Ub;\nbegin\n  writeln(Calc(4));\nend P.\n"},
      {"ua.luxia",
       "unit Ua;\ninterface\nfunction Same(x: Int32): Int32; overload;\nimplementation\nfunction Same(x: Int32): Int32; overload;\nbegin\n  return x + 10;\nend Same;\nend Ua.\n"},
      {"ub.luxia",
       "unit Ub;\ninterface\nfunction Calc(n: Int32): Int64;\nimplementation\nuses Ua;\nfunction Calc(n: Int32): Int64;\nvar r: Int64;\n  function Same(x: Float64): Float64; overload;\n  begin\n    return x * 2.0;\n  end Same;\n  procedure Mul();\n  begin\n    r := Int64(n) * 3;\n  end Mul;\nbegin\n  Mul();\n  writeln(Same(Int32(1)), \" \", Same(1.5));\n  return r;\nend Calc;\nfunction Unused(): Int32;\nvar k: Int32;\n  procedure Set();\n  begin\n    k := 1;\n  end Set;\nbegin\n  Set();\n  return k;\nend Unused;\nend Ub.\n"}},
     "11 3.0\n12\n",
     "ok",
     ""},    /* a procedural type of an interface; a routine of a unit as a value,
       qualified too; a constant of the interface naming a routine of the
       implementation, called outside through it (§ 3.15, § 4.3) */
    {{{"main.luxia",
       "program Main;\nuses Ops;\nvar f: Binary := Add;\n    g: Ops.Binary := Ops.Add;\nbegin\n  writeln(f(2, 3), \" \", g(4, 5), \" \", Mul(6, 7), \" \", f = g);\nend Main.\n"},
      {"ops.luxia",
       "unit Ops;\ninterface\ntype Binary = function(a, b: Int64): Int64;\nfunction Add(a, b: Int64): Int64;\nconst Mul: Binary = Times;\nimplementation\nfunction Add(a, b: Int64): Int64;\nbegin\n  return a + b;\nend Add;\nfunction Times(a, b: Int64): Int64;\nbegin\n  return a * b;\nend Times;\nend Ops.\n"}},
     "5 9 42 true\n",
     "ok",
     ""},    /* calls through values reach the routines given as values of their
       type (§ 11.5): two types of one profile keep two units apart, a
       conversion joins them into a circle, which shows the step */
    {{{"p.luxia",
       "program P;\nuses Ua, Ub;\nbegin\n  writeln(ax, \" \", bx);\nend P.\n"},
      {"ua.luxia",
       "unit Ua;\ninterface\ntype TA = procedure();\nvar ax: Int32;\nimplementation\n\nprocedure Local();\nbegin\n  ax := ax + 1;\nend Local;\nvar f: TA := Local;\nbegin\n  ax := 2;\n  f();\n  writeln(\"ua \", ax);\nend Ua.\n"},
      {"ub.luxia",
       "unit Ub;\ninterface\ntype TB = procedure();\nvar bx: Int32;\nprocedure Run(g: TB);\nimplementation\nuses Ua;\nprocedure RB();\nbegin\n  bx := bx + 1;\nend RB;\nprocedure Run(g: TB);\nbegin\n  g();\nend Run;\nbegin\n  bx := ax;\n  Run(RB);\n  writeln(\"ub \", bx);\nend Ub.\n"}},
     "ua 3\nub 4\n3 4\n",
     "ok",
     ""},
    {{{"p.luxia",
       "program P;\nuses Ua, Ub;\nbegin\n  writeln(ax, \" \", bx, \" \", TA(Get()) = nil);\nend P.\n"},
      {"ua.luxia",
       "unit Ua;\ninterface\ntype TA = procedure();\nvar ax: Int32;\nimplementation\n\nprocedure Local();\nbegin\n  ax := ax + 1;\nend Local;\nvar f: TA := Local;\nbegin\n  ax := 2;\n  f();\n  writeln(\"ua \", ax);\nend Ua.\n"},
      {"ub.luxia",
       "unit Ub;\ninterface\ntype TB = procedure();\nvar bx: Int32;\nprocedure Run(g: TB);\nfunction Get(): TB;\nimplementation\nuses Ua;\nprocedure RB();\nbegin\n  bx := bx + 1;\nend RB;\nprocedure Run(g: TB);\nbegin\n  g();\nend Run;\nfunction Get(): TB;\nbegin\n  return nil;\nend Get;\nbegin\n  bx := ax;\n  Run(RB);\n  writeln(\"ub \", bx);\nend Ub.\n"}},
     "",
     "errors",
     "L0076@ua.luxia:1:6"},
    /* restrictions(no_external) through a call of a value (§ 10.4) */
    {{{"p.luxia",
       "program P;\nuses Net;\npragma restrictions(no_external);\nbegin\n  writeln(Net.Call(nil));\nend.\n"},
      {"std/net.luxia",
       "unit Net;\ninterface\ntype TOp = function(): Int64;\nfunction Call(f: TOp): Int64;\nfunction Never(): TOp;\nimplementation\nfunction Connect(n: CInt): CInt; external \"c\" name \"abs\";\nfunction Open(): Int64; begin return Int64(Connect(CInt(-3))); end;\nfunction Never(): TOp; begin return Open; end;\nfunction Call(f: TOp): Int64; begin return f(); end;\nend Net.\n"}},
     "",
     "errors",
     "L0079@p.luxia:5:15"},
    /* a routine of an interface under a handler: its symbol is the one of
       its body (the set of D157 read past its end before) */
    {{{"p.luxia",
       "program P;\n"
       "uses A;\n"
       "begin\n"
       "  try\n"
       "    A.Fill(3);\n"
       "  except\n"
       "    when var e:\n"
       "      writeln(e.name, \" \", e.message);\n"
       "  end;\n"
       "  Fill(2);\n"
       "  writeln(\"end\");\n"
       "end.\n"},
      {"a.luxia",
       "unit A;\n"
       "interface\n"
       "procedure Fill(n: Int32);\n"
       "implementation\n"
       "procedure Fill(n: Int32);\n"
       "var buf: array[Int32 range 1..n] of String;\n"
       "begin\n"
       "  buf[1] := str(n);\n"
       "  if n > 2 then\n"
       "    raise RangeError with buf[1];\n"
       "  end;\n"
       "  writeln(buf[1]);\n"
       "end Fill;\n"
       "end A.\n"}},
     "RangeError 3\n2\nend\n",
     "ok",
     ""},
    /* external "runtime" (§ 8.5, D148): only in the units of the library,
       a function the runtime has, named, with its profile (a span, a
       String whole, var and out as addresses, an enumeration as its
       position); not a value; not C for no_external */
    {{{"p.luxia",
       "program P;\nuses Rt;\nprocedure Gone(s: String); external "
       "\"runtime\" name \"file_delete\";\ntype Remover = procedure(s: "
       "String);\nvar r: Remover;\nbegin\n  r := Rt.Gone;\nend P."},
      {"std/rt.luxia",
       "unit Rt;\ninterface\ntype Mode = (A, B, C);\n"
       "procedure Gone(s: String); external \"runtime\" name \"file_delete\";\n"
       "function Ok1(f: Int64; var a: array[Int64 range <>] of Byte; from, "
       "count: Int64): Int64; external \"runtime\" name \"file_read\";\n"
       "procedure Ok2(f: Int64; s: String); external \"runtime\" name "
       "\"file_write\";\n"
       "function Ok3(s: String; m: Mode): Int64; external \"runtime\" name "
       "\"file_open\";\n"
       "function Ok4(f: Int64; out s: String): Boolean; external \"runtime\" "
       "name \"file_read_line\";\n"
       "function No1(n: Int64): Int64; external \"runtime\" name \"no_such\";\n"
       "function No2(n: Int64): Int64; external \"runtime\" name "
       "\"file_close\";\n"
       "function No3(f: Int64; a: array[Int64 range <>] of Byte; from, count: "
       "Int64): Int64; external \"runtime\" name \"file_read\";\n"
       "function No4(f: Int64; s: String; from, count: Int64): Int64; "
       "external \"runtime\" name \"file_read\";\n"
       "procedure No5(s: String); external \"runtime\";\n"
       "procedure No6(f: Int64; s: String; t: String); external \"runtime\" "
       "name \"file_write\";\n"
       "implementation\nend Rt."}},
     "",
     "errors",
     "L0109@p.luxia:3:28 L0109@std/rt.luxia:9:32 L0109@std/rt.luxia:10:32 "
     "L0109@std/rt.luxia:11:86 L0109@std/rt.luxia:12:63 "
     "L0109@std/rt.luxia:13:27 L0109@std/rt.luxia:14:48 L0104@p.luxia:7:11 "
     "w:L0071@p.luxia:3:11"},
    /* the program under no_external reaches the runtime through the
       library: no boundary with C */
    {{{"p.luxia",
       "program P;\nuses Rt;\npragma restrictions(no_external);\nbegin\n  "
       "writeln(Rt.There(\"/nonexistent/x\"));\nend P."},
      {"std/rt.luxia",
       "unit Rt;\ninterface\nfunction There(s: String): Boolean; external "
       "\"runtime\" name \"file_exists\";\nimplementation\nend Rt."}},
     "false\n",
     "ok",
     ""},
    /* a unit, of the program or of the library, declares names of the
       language at its own level (§ 9, § 11.3): written alone they stay
       the language's, also in the unit; the unit's are Unit.Name; two
       units with the same one are no ambiguity; a routine of overload
       among them; a private one reached qualified in its unit */
    {{{"p.luxia",
       "program P;\nuses Pen, Log;\nvar b: Pen.Byte := 3;\n  c: Byte := "
       "200;\nbegin\n  Pen.Write(\"a\");\n  write(\"b\");\n  "
       "Log.Write(5);\n  writeln(length(\"abc\"), \" \", "
       "Pen.length(\"abc\"), \" \", Pen.count, \" \", Int64(b), \" \", c, "
       "\" \", Log.lines);\nend P."},
      {"pen.luxia",
       "unit Pen;\ninterface\ntype Byte = new Int64;\nvar count: Int64 := "
       "0;\nprocedure Write(s: String);\nfunction length(s: String): "
       "Int64;\nimplementation\nuses Log;\nvar ord: Int64 := 7;\nprocedure "
       "Write(s: String);\nbegin\n  write(\"<\", s, \">\");\n  "
       "Log.Write(s);\n  Pen.count := count + Pen.length(s);\nend "
       "Write;\nfunction length(s: String): Int64;\nbegin\n  return "
       "length(s) + Pen.ord;\nend length;\nend Pen."},
      {"std/log.luxia",
       "unit Log;\ninterface\nvar lines: Int64 := 0;\nprocedure Write(s: "
       "String); overload;\nprocedure Write(n: Int64); "
       "overload;\nimplementation\nprocedure Write(s: String); "
       "overload;\nbegin\n  Log.lines := lines + 1;\nend Write;\nprocedure "
       "Write(n: Int64); overload;\nbegin\n  Log.lines := lines + "
       "n;\nend Write;\nend Log."}},
     "<a>b3 10 8 3 200 6\n",
     "ok",
     ""},
    /* where a name of the language cannot be declared: in a program, in
       a routine of a unit (a local, a parameter), str anywhere; written
       alone as the unit spells it: the language's, misspelt, with a note
       at the unit's (§ 9, § 11.3) */
    {{{"p.luxia",
       "program P;\nuses Pen;\nvar length: Int64;\nbegin\n  "
       "Write(\"x\");\nend P."},
      {"pen.luxia",
       "unit Pen;\ninterface\nvar str: Int64;\nprocedure Write(s: "
       "String);\nimplementation\nprocedure Write(s: String);\nvar ord: "
       "Int64;\nbegin\n  Write(s);\nend Write;\nprocedure Show(write: "
       "Int64);\nbegin\nend Show;\nend Pen."}},
     "",
     "errors",
     "L0023@p.luxia:3:5 L0023@pen.luxia:3:5 L0023@pen.luxia:11:16 "
     "L0023@pen.luxia:7:5 L0022@pen.luxia:9:3 n:@pen.luxia:4:11 "
     "L0022@p.luxia:5:3 n:@pen.luxia:4:11 w:L0077@p.luxia:2:6"},
};

/* the reader of the files of a case */
static int case_reader(void *ctx, int space, const char *name,
                       const char **text, size_t *len, const char **path)
{
    const unit_case *c = ctx;
    char want[96];
    snprintf(want, sizeof(want), "%s%s.luxia",
             space == LIMBA_LUXIA_STDLIB_UNIT ? "std/" : "", name);
    for (int i = 1; i < 6 && c->f[i].name; i++)
        if (!strcmp(c->f[i].name, want)) {
            *text = c->f[i].text;
            *len = strlen(c->f[i].text);
            *path = c->f[i].name;
            return LIMBA_LUXIA_UNIT_FOUND;
        }
    return LIMBA_LUXIA_UNIT_ABSENT;
}

typedef struct {
    char buf[1024];
    size_t n;
} diag_text;

static void case_diag(void *ctx, const limba_luxia_diag *d)
{
    diag_text *t = ctx;
    if (t->n >= sizeof(t->buf) - 64)
        return;
    t->n += (size_t)snprintf(t->buf + t->n, sizeof(t->buf) - t->n,
                             "%s%s%s@%s:%u:%u", t->n ? " " : "",
                             d->severity == LIMBA_LUXIA_WARNING ? "w:"
                             : d->severity == LIMBA_LUXIA_NOTE  ? "n:"
                                                                : "",
                             d->code, d->file ? d->file : "", d->line, d->col);
}

extern char **environ;

/* the command luxia --emit=lir of the same build (luxia-asan beside
   test_luxia-asan)
   on the units in files, with -I both ways and --stdlib: it ends with 0,
   a leak included under asan, and its .lir prints what is expected */
static int test_luxia_command(void)
{
    char self[4096];
    ssize_t n = readlink("/proc/self/exe", self, sizeof(self) - 1);
    if (n <= 0) {
        fprintf(stderr, "test_luxia: luxia command: no /proc/self/exe\n");
        return 1;
    }
    self[n] = 0;
    char *slash = strrchr(self, '/');
    const char *suffix = strstr(slash ? slash : self, "test_luxia");
    suffix = suffix ? suffix + strlen("test_luxia") : "";
    char luxia[4200], out[4200];
    snprintf(luxia, sizeof(luxia), "%.*s/luxia%s",
             slash ? (int)(slash - self) : 1, slash ? self : ".", suffix);
    const char *home = getenv("HOME");
    snprintf(out, sizeof(out), "%s/tmp", home ? home : ".");
    mkdir(out, 0777);
    snprintf(out, sizeof(out), "%s/tmp/luxia", home ? home : ".");
    mkdir(out, 0777);
    snprintf(out, sizeof(out), "%s/tmp/luxia/test_luxia-%ld.lir",
             home ? home : ".", (long)getpid());
    char *args[] = {luxia,
                    "--emit=lir",
                    "-I",
                    "tests",
                    "-Itests/benchmarks",
                    "--stdlib=tests/units/std",
                    "-o",
                    out,
                    "tests/units/orbits.luxia",
                    NULL};
    pid_t pid;
    int status = -1;
    if (posix_spawn(&pid, luxia, NULL, NULL, args, environ) != 0 ||
        waitpid(pid, &status, 0) != pid) {
        fprintf(stderr, "test_luxia: luxia command: %s does not run\n", luxia);
        return 1;
    }
    int failures = 0;
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        fprintf(stderr, "test_luxia: luxia command: %s ended with %d\n", luxia,
                WIFEXITED(status) ? WEXITSTATUS(status) : -1);
        failures++;
    }
    size_t llen, elen, olen = 0;
    char *lir = slurp(out, &llen);
    char *exp = slurp("tests/units/expected/orbits.out", &elen);
    limba_diag d = {{0}, 0};
    limba_module *m = lir ? limba_read((const uint8_t *)lir, llen, &d) : NULL;
    char end[256] = "errors";
    char *got =
        m ? run_module(m, NULL, 0, 0, NULL, end, sizeof(end), &olen) : NULL;
    if (!failures && (!exp || strcmp(end, "ok") || olen != elen ||
                      (olen && memcmp(got, exp, olen)))) {
        fprintf(stderr,
                "test_luxia: luxia command: %s ended %s, printed %zu bytes "
                "(%zu expected)\n",
                out, end, olen, exp ? elen : 0);
        failures++;
    }
    free(got);
    free(exp);
    free(lir);
    limba_module_free(m);
    unlink(out);
    return failures;
}

/* what the module of a program with units holds: only what is reached
   (no routine of C that no call reaches, § 8.5), names after the unit;
   a unit compiled alone gives nothing */
static int test_unit_module(void)
{
    static const unit_case c = {
        {{"p.luxia", "program P; uses U; begin writeln(U.Used()); end."},
         {"u.luxia",
          "unit U;\ninterface\nfunction Used(): Int64;\nfunction "
          "Unused(): Int64;\nimplementation\nfunction Len(s: CString): "
          "CSizeT; external \"c\" name \"strlen\";\nfunction Used(): Int64; "
          "begin return 7; end;\nfunction Unused(): Int64; begin return "
          "Int64(Len(nil)); end;\nend U."}},
        "7\n",
        "ok",
        ""};
    int failures = 0;
    limba_luxia_options o = {0};
    o.verify = true; /* an IR not valid is an error, not a crash */
    o.read_unit = case_reader;
    o.read_ctx = (void *)&c;
    limba_luxia_consumer k = {0};
    k.keep_bodies = true;
    limba_module *m = NULL;
    int st = limba_luxia_compile_text(c.f[0].name, c.f[0].text,
                                      strlen(c.f[0].text), &o, &k, &m);
    bool ok =
        st == LIMBA_LUXIA_OK && m && m->nexterns == 0 && m->nfuncs == 2 &&
        limba_func_find(m, limba_str_intern(m, "U.Used", 6)) != LIMBA_NONE;
    if (!ok) {
        fprintf(stderr,
                "test_luxia: unit module: status %d, %u functions, "
                "%u externs: only main and U.Used are expected\n",
                st, m ? m->nfuncs : 0, m ? m->nexterns : 0);
        failures++;
    }
    limba_module_free(m);
    m = NULL;
    st = limba_luxia_compile_text(c.f[1].name, c.f[1].text, strlen(c.f[1].text),
                                  &o, &k, &m);
    if (st != LIMBA_LUXIA_OK || m) {
        fprintf(stderr, "test_luxia: a unit alone: status %d, %s\n", st,
                m ? "a module" : "no module");
        failures++;
    }
    limba_module_free(m);
    return failures;
}

/* a program with units in files: tests/units, the library in std/
   (§ 11.4), what it prints in expected/ */
static int test_unit_files(void)
{
    limba_luxia_options o = {0};
    o.verify = true; /* an IR not valid is an error, not a crash */
    o.stdlib_path = "tests/units/std";
    limba_luxia_consumer k = {0};
    k.keep_bodies = true;
    limba_module *m = NULL;
    int st = limba_luxia_compile_file("tests/units/orbits.luxia", &o, &k, &m);
    size_t elen, olen = 0;
    char *exp = slurp("tests/units/expected/orbits.out", &elen);
    char end[256] = "errors";
    char *out =
        m ? run_module(m, NULL, 0, 0, NULL, end, sizeof(end), &olen) : NULL;
    int failures = 0;
    if (st != LIMBA_LUXIA_OK || !exp || strcmp(end, "ok") || olen != elen ||
        (olen && memcmp(out, exp, olen))) {
        fprintf(stderr,
                "test_luxia: tests/units/orbits.luxia: status "
                "%d, ended %s, printed %zu bytes (%zu expected)\n",
                st, end, olen, exp ? elen : 0);
        failures++;
    }
    free(out);
    free(exp);
    limba_module_free(m);
    return failures;
}

/* the functions comparing records and arrays have names that do not
   change from one compilation to the next (§ 6.2): T$eq for a type with a
   name, $eqN for an anonymous one; the same source, the same bytes */
static int test_eq_names(void)
{
    static const char src[] =
        "program P;\ntype V2 = record x, y: Float64; end; Row = array[Int32 "
        "range 1..2] of V2;\nvar a, b: Row; c, d: array[Int32 range 1..3] of "
        "Int32; e, f: array[Int32 range 1..2] of Row;\nbegin a[1].x := 1.0; "
        "writeln(a = b, c = d, e = f, a[1] = b[2]);\nend P.";
    static const char *names[] = {"V2$eq", "Row$eq", "$eq1", "$eq2"};
    uint8_t *buf[2] = {NULL, NULL};
    size_t len[2] = {0, 0};
    int failures = 0;
    for (int i = 0; i < 2; i++) {
        limba_luxia_options o = {0};
        o.verify = true; /* an IR not valid is an error, not a crash */
        limba_luxia_consumer k = {0};
        k.keep_bodies = true;
        limba_module *m = NULL;
        int st =
            limba_luxia_compile_text("p.luxia", src, strlen(src), &o, &k, &m);
        if (st != LIMBA_LUXIA_OK || !m || limba_write(m, &buf[i], &len[i])) {
            fprintf(stderr, "test_luxia: comparison names: status %d\n", st);
            failures++;
        }
        for (size_t j = 0; m && i == 0 && j < COUNT(names); j++)
            if (limba_func_find(
                    m, limba_str_intern(m, names[j], strlen(names[j]))) ==
                LIMBA_NONE) {
                fprintf(stderr, "test_luxia: no function %s\n", names[j]);
                failures++;
            }
        limba_module_free(m);
    }
    if (len[0] != len[1] || (len[0] && memcmp(buf[0], buf[1], len[0]))) {
        fprintf(stderr, "test_luxia: two compilations, two modules\n");
        failures++;
    }
    free(buf[0]);
    free(buf[1]);
    return failures;
}

/* one case of units: at -O0 and -O1, what it prints and how it ends,
   the diagnoses; the program's arguments argv */
static int run_unit_case(const unit_case *c, const char *what, size_t i,
                         int argc, char **argv)
{
    char out_end[2][256] = {"errors", "errors"};
    char *out[2] = {NULL, NULL};
    size_t len[2] = {0, 0};
    diag_text dt = {{0}, 0};
    for (int level = 0; level < 2; level++) {
        limba_luxia_options o = {0};
        o.verify = true; /* an IR not valid is an error, not a crash */
        o.level = level;
        o.read_unit = case_reader;
        o.read_ctx = (void *)c;
        diag_text mine = {{0}, 0};
        limba_luxia_consumer k = {0};
        k.ctx = &mine;
        k.diag = case_diag;
        k.keep_bodies = true;
        limba_module *m = NULL;
        limba_luxia_compile_text(c->f[0].name, c->f[0].text,
                                 strlen(c->f[0].text), &o, &k, &m);
        if (level == 0)
            dt = mine;
        if (m) {
            out[level] = run_module(m, NULL, 0, argc, argv, out_end[level],
                                    sizeof(out_end[level]), &len[level]);
            limba_module_free(m);
        }
    }
    const char *o = out[0] ? out[0] : "";
    char *at = strstr(out_end[0], " at ");
    if (at && !strstr(c->end, " at "))
        *at = 0;
    bool optdiff =
        len[0] != len[1] || (len[0] && memcmp(out[0], out[1], len[0]));
    int failures = 0;
    if (strcmp(o, c->out) || strcmp(out_end[0], c->end) ||
        strcmp(dt.buf, c->diags) || optdiff) {
        fprintf(stderr,
                "test_luxia: %s case %zu\n  printed  \"%s\"\n  expected "
                "\"%s\"\n  ended    %s\n  expected %s\n  diags    %s\n  "
                "expected %s%s\n",
                what, i, o, c->out, out_end[0], c->end, dt.buf, c->diags,
                optdiff ? "\n  -O1 printed something else" : "");
        failures++;
    }
    free(out[0]);
    free(out[1]);
    return failures;
}

static int test_units(void)
{
    int failures = test_unit_module() + test_unit_files() +
                   test_luxia_command() + test_eq_names();
    for (size_t i = 0; i < COUNT(unit_cases); i++)
        failures += run_unit_case(&unit_cases[i], "unit", i, 0, NULL);
    return failures;
}

/* ---- the unit Files of the library (stdlib/files.luxia, D147) ---- */

/* the programs of the files: their first argument a directory of their
   own, under $HOME/tmp/luxia */
static const struct {
    const char *text, *out, *end;
} file_cases[] = {
    /* a file written, appended, read by lines and by bytes, removed; under no_external */
    {"program P;\n"
     "uses Files;\n"
     "pragma restrictions(no_external);\n"
     "var f: File; s: String; n: Int64;\n"
     "  b: array[Int64 range 1..8] of Byte;\n"
     "begin\n"
     "  f := Open(arg(1) & \"/a.txt\", Writing);\n"
     "  WriteLine(f, \"one\");\n"
     "  Files.Write(f, \"two\");\n"
     "  WriteLine(f, \"\");\n"
     "  for var i: Int64 := 1 to 8 do b[i] := Byte(64 + i); end;\n"
     "  Files.WriteBytes(f, b, 2, 3);\n"
     "  Close(f);\n"
     "  f := Open(arg(1) & \"/a.txt\", Appending);\n"
     "  WriteLine(f, \"+\");\n"
     "  Close(f);\n"
     "  writeln(Exists(arg(1) & \"/a.txt\"));\n"
     "  f := Open(arg(1) & \"/a.txt\");\n"
     "  while Files.ReadLine(f, s) do writeln(\"[\", s, \"]\"); end;\n"
     "  writeln(Files.ReadLine(f, s), length(s));\n"
     "  Close(f);\n"
     "  f := Open(arg(1) & \"/a.txt\");\n"
     "  n := Files.ReadBytes(f, b, 3, 6);\n"
     "  write(n, \" \");\n"
     "  for var i: Int64 := 3 to 2 + n do write(chr(b[i])); end;\n"
     "  writeln();\n"
     "  Close(f);\n"
     "  Delete(arg(1) & \"/a.txt\");\n"
     "  writeln(Exists(arg(1) & \"/a.txt\"));\n"
     "end P.",
     "true\n[one]\n[two]\n[BCD+]\nfalse0\n6 one\ntw\nfalse\n",
     "ok"},
    /* the errors, all taken: a file missing, a 0 byte in the name, reading a file opened for writing and the other way, a file closed, a span outside the array, a directory */
    {"program P;\n"
     "uses Files;\n"
     "var f, g: File; s: String;\n"
     "  b: array[Int64 range 1..4] of Byte;\n"
     "  name: String;\n"
     "begin\n"
     "  name := arg(1) & \"/b.txt\";\n"
     "  try f := Open(name); except when InputOutputError var e: writeln(e.name, \" \", e.message = \"not found: \" & name); end;\n"
     "  try Delete(name); except when var e: writeln(e.name, \" \", e.message = \"not found: \" & name); end;\n"
     "  try f := Open(name & chr(0)); except when var e: writeln(e.name, \" \", e.message); end;\n"
     "  f := Open(name, Writing);\n"
     "  try writeln(Files.ReadLine(f, s)); except when var e: writeln(e.name, \" \", e.message); end;\n"
     "  Close(f);\n"
     "  try Close(f); except when var e: writeln(e.name, \" \", e.message); end;\n"
     "  try Files.Write(f, \"x\"); except when var e: writeln(e.name, \" \", e.message); end;\n"
     "  g := Open(name);\n"
     "  try WriteLine(g, \"x\"); except when var e: writeln(e.name, \" \", e.message); end;\n"
     "  try writeln(Files.ReadBytes(g, b, 2, 4)); except when var e: writeln(e.name, \" \", e.message); end;\n"
     "  try writeln(Files.ReadBytes(g, b, 1, -1)); except when var e: writeln(e.name, \" \", e.message); end;\n"
     "  writeln(Files.ReadBytes(g, b, 5, 0));\n"
     "  Close(g);\n"
     "  try f := Open(arg(1)); except when var e: writeln(e.name, \" \", e.message = \"cannot open: \" & arg(1)); end;\n"
     "  Delete(name);\n"
     "end P.",
     "InputOutputError true\nInputOutputError true\nRangeError value out of "
     "range\nInputOutputError input/output error\nProgramError invalid file "
     "handle\nProgramError invalid file handle\nInputOutputError input/output "
     "error\nIndexError index out of range\nRangeError value out of "
     "range\n0\nInputOutputError true\n",
     "ok"},
    /* an exception no one takes: the file still open is written at the end */
    {"program P;\n"
     "uses Files;\n"
     "var f: File;\n"
     "begin\n"
     "  f := Open(arg(1) & \"/c.txt\", Writing);\n"
     "  WriteLine(f, \"kept at the end\");\n"
     "  f := Open(arg(1) & \"/none.txt\");\n"
     "end P.",
     "",
     "trap 107 at 7:8"},
    /* what the program before wrote (at -O0 and -O1) */
    {"program P;\n"
     "uses Files;\n"
     "var f: File; s: String;\n"
     "begin\n"
     "  f := Open(arg(1) & \"/c.txt\");\n"
     "  while Files.ReadLine(f, s) do writeln(s); end;\n"
     "  Close(f);\n"
     "end P.",
     "kept at the end\n",
     "ok"},
};

static int test_files(void)
{
    size_t llen;
    char *lib = slurp("stdlib/files.luxia", &llen);
    if (!lib) {
        fprintf(stderr, "test_luxia: no stdlib/files.luxia\n");
        return 1;
    }
    const char *home = getenv("HOME");
    char dir[4096];
    snprintf(dir, sizeof(dir), "%s/tmp", home ? home : ".");
    mkdir(dir, 0777);
    snprintf(dir, sizeof(dir), "%s/tmp/luxia", home ? home : ".");
    mkdir(dir, 0777);
    snprintf(dir, sizeof(dir), "%s/tmp/luxia/test_luxia-files-%ld",
             home ? home : ".", (long)getpid());
    mkdir(dir, 0777);
    char *argv[] = {dir, NULL};
    int failures = 0;
    for (size_t i = 0; i < COUNT(file_cases); i++) {
        unit_case c = {{{"p.luxia", file_cases[i].text},
                        {"std/files.luxia", lib}},
                       file_cases[i].out,
                       file_cases[i].end,
                       ""};
        failures += run_unit_case(&c, "file", i, 1, argv);
    }
    char made[4200];
    snprintf(made, sizeof(made), "%s/c.txt", dir);
    unlink(made); /* of the third program, read by the fourth */
    if (rmdir(dir) != 0) {
        fprintf(stderr, "test_luxia: files: %s not left empty\n", dir);
        failures++;
    }
    free(lib);
    return failures;
}

/* ---- the names of the standard library ---- */

/* a set of names, "Unit" and "Unit.Name", as written */
typedef struct {
    char **v;
    size_t n, cap;
} name_set;

static void name_set_add(name_set *s, const char *unit, const char *name,
                         size_t len)
{
    char buf[512];
    if (name)
        snprintf(buf, sizeof(buf), "%s.%.*s", unit, (int)len, name);
    else
        snprintf(buf, sizeof(buf), "%s", unit);
    for (size_t i = 0; i < s->n; i++)
        if (strcmp(s->v[i], buf) == 0)
            return; /* an overload, or one heading naming it twice */
    if (s->n == s->cap) {
        s->cap = s->cap ? 2 * s->cap : 32;
        s->v = realloc(s->v, s->cap * sizeof(*s->v));
    }
    s->v[s->n++] = strdup(buf);
}

static bool name_set_has(const name_set *s, const char *x)
{
    for (size_t i = 0; i < s->n; i++)
        if (strcmp(s->v[i], x) == 0)
            return true;
    return false;
}

static void name_set_free(name_set *s)
{
    for (size_t i = 0; i < s->n; i++)
        free(s->v[i]);
    free(s->v);
}

/* the bytes of the NAME node n as the file writes them: an identifier, or
   an operator in its quotes */
static const char *written_name(const limba_source *src,
                                const limba_lx_ast *t, uint32_t n,
                                size_t *len)
{
    const limba_lx_node *x = &t->node[n];
    const limba_srcfile *f = &src->file[0];
    const char *p = f->text + (x->loc - f->base);
    if (x->flags & LXN_F_OPNAME) {
        *len = x->b;
        return p;
    }
    size_t k = 0;
    while (p[k] == '_' || (p[k] >= '0' && p[k] <= '9') ||
           ((p[k] | 32) >= 'a' && (p[k] | 32) <= 'z') ||
           (unsigned char)p[k] >= 0x80)
        k++;
    *len = k;
    return p;
}

/* the names the interface of the unit in path (its text, if not NULL)
   declares, into s: the unit, then Unit.Name for each type, value of an
   enumeration, constant, variable and routine; false if the file is not a
   unit that parses */
static bool interface_names(const char *path, const char *text, name_set *s)
{
    limba_source src;
    limba_source_init(&src);
    bool ok = false;
    if ((text ? limba_source_add(&src, path, text, strlen(text))
              : limba_source_load(&src, path)) == UINT32_MAX) {
        limba_source_free(&src);
        return false;
    }
    limba_report rep;
    limba_report_init(&rep, &src, 'L', 0);
    limba_lx lx;
    limba_lx_init(&lx);
    limba_lx_run(&lx, &src, 0, &rep);
    limba_lx_ast t;
    limba_lx_ast_init(&t);
    limba_lx_parse(&t, &lx, &src, &rep);
    const limba_lx_node *u = &t.node[t.root];
    if (rep.errors == 0 && t.root && u->kind == LXN_UNIT) {
        size_t len;
        const char *w = written_name(&src, &t, u->a, &len);
        char unit[256];
        snprintf(unit, sizeof(unit), "%.*s", (int)len, w);
        name_set_add(s, unit, NULL, 0);
        for (uint32_t i = 0; i < t.node[u->b].b; i++) {
            const limba_lx_node *d = &t.node[limba_lx_list_at(&t, u->b, i)];
            uint32_t names = 0;
            switch (d->kind) {
            case LXN_CONST:
            case LXN_ROUTINE:
                w = written_name(&src, &t, d->a, &len);
                name_set_add(s, unit, w, len);
                break;
            case LXN_TYPEDECL:
                w = written_name(&src, &t, d->a, &len);
                name_set_add(s, unit, w, len);
                if (d->b && t.node[d->b].kind == LXN_TENUM)
                    names = t.node[d->b].a;
                break;
            case LXN_VAR:
                names = d->a;
                break;
            default: /* uses, pragmas */
                break;
            }
            for (uint32_t j = 0; names && j < t.node[names].b; j++) {
                w = written_name(&src, &t, limba_lx_list_at(&t, names, j),
                                 &len);
                name_set_add(s, unit, w, len);
            }
        }
        ok = true;
    }
    limba_lx_ast_free(&t);
    limba_lx_free(&lx);
    limba_report_free(&rep);
    limba_source_free(&src);
    return ok;
}

/* the names a document of the library describes, into s: every code span
   of a "## " heading is a unit, every one of a "### " heading Unit.Name */
static void document_names(const char *text, name_set *s)
{
    for (const char *line = text; *line;) {
        const char *end = strchr(line, '\n');
        if (!end)
            end = line + strlen(line);
        bool unit = strncmp(line, "## ", 3) == 0;
        if (unit || strncmp(line, "### ", 4) == 0) {
            for (const char *p = line; p < end;) {
                const char *a = memchr(p, '`', end - p);
                const char *b = a ? memchr(a + 1, '`', end - a - 1) : NULL;
                if (!b)
                    break;
                char span[512];
                snprintf(span, sizeof(span), "%.*s", (int)(b - a - 1), a + 1);
                name_set_add(s, span, NULL, 0);
                p = b + 1;
            }
        }
        line = *end ? end + 1 : end;
    }
}

/* the names declared and not described, and described and not declared,
   each told on out if not NULL: how many */
static int names_compare(const name_set *have, const name_set *told,
                         const char *doc, FILE *out)
{
    int failures = 0;
    for (size_t i = 0; i < have->n; i++)
        if (!name_set_has(told, have->v[i])) {
            if (out)
                fprintf(out,
                        "test_luxia: library: %s is declared, not "
                        "described in %s\n",
                        have->v[i], doc);
            failures++;
        }
    for (size_t i = 0; i < told->n; i++)
        if (!name_set_has(have, told->v[i])) {
            if (out)
                fprintf(out,
                        "test_luxia: library: %s is described in %s, not "
                        "declared in stdlib\n",
                        told->v[i], doc);
            failures++;
        }
    return failures;
}

/* the check itself, on a unit and a document of its own: one name
   missing each way, a value of an enumeration, a routine written twice
   (overload) and a name differing only in case */
static int library_names_probe(void)
{
    static const char unit[] =
        "unit Probe;\n"
        "interface\n"
        "type Shade = (Dark, Light);\n"
        "const Top: Int64 = 3;\n"
        "procedure Show(x: Int64); overload;\n"
        "procedure Show(x: Boolean); overload;\n"
        "var Count: Int64;\n"
        "implementation\n"
        "procedure Show(x: Int64); begin end Show;\n"
        "procedure Show(x: Boolean); begin end Show;\n"
        "end Probe.\n";
    static const char doc[] = "## Unit `Probe`\n"
                              "### `Probe.Shade`, `Probe.Dark`\n"
                              "### `Probe.Top`, `Probe.Show`\n"
                              "### `Probe.count`\n"
                              "### `Probe.Hidden`\n";
    name_set have = {0}, told = {0};
    int failures = 0;
    if (!interface_names("probe.luxia", unit, &have) || have.n != 7) {
        fprintf(stderr, "test_luxia: library: the probe unit gives %zu "
                        "names, not 7\n",
                have.n);
        failures++;
    }
    document_names(doc, &told);
    /* Light and Count not described, count and Hidden not declared */
    int n = names_compare(&have, &told, "the probe", NULL);
    if (n != 4) {
        fprintf(stderr, "test_luxia: library: the probe gives %d "
                        "differences, not 4\n",
                n);
        failures++;
    }
    name_set_free(&have);
    name_set_free(&told);
    return failures;
}

/* every name the interfaces of stdlib/ declare is described in the
   document of the library, and every name it describes is declared */
static int test_library_names(unsigned *count)
{
    int probe = library_names_probe();
    const char *doc = "doc/luxia-std-0.md";
    size_t len;
    char *text = slurp(doc, &len);
    if (!text) {
        doc = "job/docs/libreria_std.md"; /* the draft, until published */
        text = slurp(doc, &len);
    }
    struct stat st;
    if (!text) {
        if (stat("job", &st) == 0) {
            fprintf(stderr, "test_luxia: no document of the library\n");
            return probe + 1;
        }
        printf("test_luxia: no document of the library: names not "
               "checked\n");
        return probe;
    }
    name_set have = {0}, told = {0};
    int failures = probe;
    DIR *dir = opendir("stdlib");
    struct dirent *e;
    while (dir && (e = readdir(dir))) {
        size_t n = strlen(e->d_name);
        if (n < 7 || strcmp(e->d_name + n - 6, ".luxia") != 0)
            continue;
        char path[512];
        snprintf(path, sizeof(path), "stdlib/%s", e->d_name);
        if (!interface_names(path, NULL, &have)) {
            fprintf(stderr, "test_luxia: %s is not a unit that parses\n",
                    path);
            failures++;
        }
    }
    if (!dir) {
        fprintf(stderr, "test_luxia: no stdlib\n");
        failures++;
    } else
        closedir(dir);
    document_names(text, &told);
    failures += names_compare(&have, &told, doc, stderr);
    *count = have.n;
    name_set_free(&have);
    name_set_free(&told);
    free(text);
    return failures;
}

/* ---- the rules of the standard library (the proposal, § 5) ---- */

/* the names more than one unit of stdlib/ may give, for the same
   operation on other types, each with overload in all of them (rule 1);
   Upper and Lower come with Chars and Strings */
static const char *const library_twice[] = {NULL};
/* the names of the language a unit of stdlib/ declares, reached only
   qualified (D159) */
static const char *const library_language[] = {
    "Files.Write", "Files.ReadLine", "Files.ReadBytes", "Files.WriteBytes",
    NULL};

/* a name an interface declares */
typedef struct {
    char unit[64], name[128], fold[128];
    bool overload; /* a routine with overload */
    bool lang;     /* a name of the language */
    bool free;     /* an operator or str: no rule of case */
} lib_decl;

/* a use of a name in a unit not qualified, of no name the file declares */
typedef struct {
    char unit[64], name[128], fold[128];
} lib_use;

typedef struct {
    lib_decl *d;
    size_t nd, capd;
    lib_use *u;
    size_t nu, capu;
    char units[16][64];
    size_t nunits;
    FILE *out; /* the messages, one a line */
    int count;
} lib_check;

static void lib_say(lib_check *k, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vfprintf(k->out, fmt, ap);
    va_end(ap);
    fputc('\n', k->out);
    k->count++;
}

/* the units of one file into k: what its interface declares, and the
   names it uses unqualified that it never declares (a name of the
   language is never one of a unit, D159) */
static bool lib_read(lib_check *k, const char *path)
{
    limba_source src;
    limba_source_init(&src);
    if (limba_source_load(&src, path) == UINT32_MAX) {
        limba_source_free(&src);
        return false;
    }
    limba_report rep;
    limba_report_init(&rep, &src, 'L', 0);
    limba_lx lx;
    limba_lx_init(&lx);
    limba_lx_run(&lx, &src, 0, &rep);
    limba_lx_ast t;
    limba_lx_ast_init(&t);
    limba_lx_parse(&t, &lx, &src, &rep);
    const limba_lx_node *u = &t.node[t.root];
    bool ok = rep.errors == 0 && t.root && u->kind == LXN_UNIT &&
              k->nunits < COUNT(k->units);
    if (ok) {
        limba_lxs S;
        limba_lxs_init(&S, &t, &lx, &src, &rep);
        size_t len;
        const char *w = written_name(&src, &t, u->a, &len);
        char *unit = k->units[k->nunits++];
        snprintf(unit, sizeof(k->units[0]), "%.*s", (int)len, w);
        /* the names declared anywhere in the file */
        bool *mine = calloc(limba_strtab_count(lx.names) + 1, 1);
        for (uint32_t n = 1; n < t.nnode; n++)
            if (t.node[n].kind == LXN_NAME &&
                !(t.node[n].flags & LXN_F_OPNAME))
                mine[t.node[n].a] = true;
        for (uint32_t i = 0; i < t.node[u->b].b; i++) {
            const limba_lx_node *d = &t.node[limba_lx_list_at(&t, u->b, i)];
            uint32_t one[1], *names = one, nn = 0;
            switch (d->kind) {
            case LXN_CONST:
            case LXN_ROUTINE:
            case LXN_TYPEDECL:
                one[0] = d->a;
                nn = 1;
                break;
            case LXN_VAR:
                names = &t.pool[t.node[d->a].a];
                nn = t.node[d->a].b;
                break;
            default:
                break;
            }
            uint32_t lits = d->kind == LXN_TYPEDECL && d->b &&
                                    t.node[d->b].kind == LXN_TENUM
                                ? t.node[d->b].a
                                : 0;
            for (uint32_t j = 0; j < nn + (lits ? t.node[lits].b : 0); j++) {
                uint32_t n = j < nn ? names[j]
                                    : limba_lx_list_at(&t, lits, j - nn);
                LIMBA_GROW(k->d, k->nd, k->capd);
                lib_decl *x = &k->d[k->nd++];
                memset(x, 0, sizeof(*x));
                snprintf(x->unit, sizeof(x->unit), "%s", unit);
                w = written_name(&src, &t, n, &len);
                snprintf(x->name, sizeof(x->name), "%.*s", (int)len, w);
                const char *f = limba_strtab_get(lx.names, t.node[n].a, &len);
                snprintf(x->fold, sizeof(x->fold), "%.*s", (int)len, f);
                x->overload = d->kind == LXN_ROUTINE && j < nn &&
                              (d->flags & LXN_F_OVERLOAD);
                x->free = (t.node[n].flags & LXN_F_OPNAME) ||
                          strcmp(x->fold, "str") == 0;
                x->lang = !(t.node[n].flags & LXN_F_OPNAME) &&
                          limba_sym_local(&S.st, S.universe, t.node[n].a);
            }
        }
        /* the uses: names, and the names of types, not after a unit */
        for (uint32_t n = 1; n < t.nnode; n++) {
            const limba_lx_node *x = &t.node[n];
            bool use = x->kind == LXN_REF ||
                       (x->kind == LXN_TNAME && !x->d) ||
                       (x->kind == LXN_TBOX && !x->b);
            if (!use || mine[x->a] ||
                limba_sym_local(&S.st, S.universe, x->a))
                continue;
            LIMBA_GROW(k->u, k->nu, k->capu);
            lib_use *y = &k->u[k->nu++];
            snprintf(y->unit, sizeof(y->unit), "%s", unit);
            w = lxs_text_at(&S, x->loc);
            len = lxs_ident_len(w);
            snprintf(y->name, sizeof(y->name), "%.*s", (int)len, w);
            const char *f = limba_strtab_get(lx.names, x->a, &len);
            snprintf(y->fold, sizeof(y->fold), "%.*s", (int)len, f);
        }
        free(mine);
        limba_lxs_free(&S);
    }
    limba_lx_ast_free(&t);
    limba_lx_free(&lx);
    limba_report_free(&rep);
    limba_source_free(&src);
    return ok;
}

static bool in_list(const char *const *list, size_t n, const char *x)
{
    for (size_t i = 0; i < n; i++)
        if (strcmp(list[i], x) == 0)
            return true;
    return false;
}

/* the diagnoses of a compilation, into a check */
typedef struct {
    lib_check *k;
    int rule; /* 3: the errors, 8: the warnings */
    const char *what;
} lib_diags;

static void lib_diag(void *ctx, const limba_luxia_diag *d)
{
    lib_diags *x = ctx;
    if (x->rule == 3 && d->severity == LIMBA_LUXIA_ERROR)
        lib_say(x->k, "rule 3: %s", d->code[0] ? d->code : d->message);
    if (x->rule == 8 && d->severity == LIMBA_LUXIA_WARNING)
        lib_say(x->k, "rule 8: %s in %s", d->code[0] ? d->code : d->message,
                x->what);
}

/* the rules of the library of the directory dir, with the two lists
   (twice, lang: ntwice and nlang names), on out: rule 5 (PascalCase),
   rule 1 (a name in two units only from the list, with overload in
   all), the names of the language only from the second list (D159),
   both lists checked both ways, rule 2 (between units only qualified),
   rule 3 (a program that uses every unit compiles under no_external),
   rule 8 (no warning compiling each unit); the units in the order of
   their files; how many messages */
static int library_rules(const char *dir, const char *const *twice,
                         size_t ntwice, const char *const *lang, size_t nlang,
                         FILE *out)
{
    lib_check k = {0};
    k.out = out;
    char *files[16];
    size_t nf = 0;
    DIR *dd = opendir(dir);
    struct dirent *e;
    while (dd && (e = readdir(dd))) {
        size_t n = strlen(e->d_name);
        if (n > 6 && strcmp(e->d_name + n - 6, ".luxia") == 0 && nf < 16)
            files[nf++] = strdup(e->d_name);
    }
    if (dd)
        closedir(dd);
    for (size_t i = 1; i < nf; i++) /* in order: the messages too */
        for (size_t j = i; j > 0 && strcmp(files[j - 1], files[j]) > 0; j--) {
            char *s = files[j];
            files[j] = files[j - 1];
            files[j - 1] = s;
        }
    for (size_t i = 0; i < nf; i++) {
        char path[512];
        snprintf(path, sizeof(path), "%s/%s", dir, files[i]);
        if (!lib_read(&k, path))
            lib_say(&k, "%s is not a unit that parses", path);
    }
    /* rule 5 */
    for (size_t u = 0; u < k.nunits; u++)
        if (!(k.units[u][0] >= 'A' && k.units[u][0] <= 'Z'))
            lib_say(&k, "rule 5: the unit %s is not in PascalCase",
                    k.units[u]);
    for (size_t i = 0; i < k.nd; i++)
        if (!k.d[i].free && !(k.d[i].name[0] >= 'A' && k.d[i].name[0] <= 'Z'))
            lib_say(&k, "rule 5: %s.%s is not in PascalCase", k.d[i].unit,
                    k.d[i].name);
    /* rule 1: each name once, the first declaration of it */
    for (size_t i = 0; i < k.nd; i++) {
        bool first = true;
        for (size_t j = 0; j < i && first; j++)
            first = strcmp(k.d[j].fold, k.d[i].fold) != 0;
        if (!first)
            continue;
        char where[512] = "";
        size_t units = 0;
        const char *last = "";
        for (size_t j = i; j < k.nd; j++) {
            if (strcmp(k.d[j].fold, k.d[i].fold) || !strcmp(k.d[j].unit, last))
                continue;
            last = k.d[j].unit;
            units++;
            size_t n = strlen(where);
            snprintf(where + n, sizeof(where) - n, "%sin %s",
                     units > 1 ? " and " : "", k.d[j].unit);
        }
        bool listed = in_list(twice, ntwice, k.d[i].name);
        if (units > 1 && !listed)
            lib_say(&k, "rule 1: %s is %s, and not in the list", k.d[i].name,
                    where);
        for (size_t j = i; listed && j < k.nd; j++)
            if (!strcmp(k.d[j].fold, k.d[i].fold) && !k.d[j].overload)
                lib_say(&k, "rule 1: %s is in the list, without overload in %s",
                        k.d[i].name, k.d[j].unit);
    }
    for (size_t l = 0; l < ntwice; l++) {
        size_t units = 0;
        const char *last = "";
        for (size_t j = 0; j < k.nd; j++)
            if (!strcmp(k.d[j].name, twice[l]) && strcmp(k.d[j].unit, last)) {
                last = k.d[j].unit;
                units++;
            }
        if (units < 2)
            lib_say(&k, "rule 1: %s is in the list, and in fewer than two units",
                    twice[l]);
    }
    /* D159: the names of the language */
    for (size_t i = 0; i < k.nd; i++) {
        char q[256];
        snprintf(q, sizeof(q), "%s.%s", k.d[i].unit, k.d[i].name);
        bool again = false;
        for (size_t j = 0; j < i && !again; j++)
            again = !strcmp(k.d[j].unit, k.d[i].unit) &&
                    !strcmp(k.d[j].name, k.d[i].name);
        if (k.d[i].lang && !again && !in_list(lang, nlang, q))
            lib_say(&k, "D159: %s is a name of the language, not in the list",
                    q);
    }
    for (size_t l = 0; l < nlang; l++) {
        bool found = false;
        for (size_t j = 0; j < k.nd && !found; j++) {
            char q[256];
            snprintf(q, sizeof(q), "%s.%s", k.d[j].unit, k.d[j].name);
            found = k.d[j].lang && !strcmp(q, lang[l]);
        }
        if (!found)
            lib_say(&k,
                    "D159: %s is in the list, and no unit declares it as a "
                    "name of the language",
                    lang[l]);
    }
    /* rule 2: a name of another unit, unqualified */
    for (size_t i = 0; i < k.nu; i++)
        for (size_t j = 0; j < k.nd; j++)
            if (strcmp(k.d[j].unit, k.u[i].unit) &&
                !strcmp(k.d[j].fold, k.u[i].fold)) {
                lib_say(&k, "rule 2: %s names %s of %s unqualified",
                        k.u[i].unit, k.u[i].name, k.d[j].unit);
                break;
            }
    /* rule 3: every unit used by one program, under no_external */
    if (k.nunits) {
        char prog[2048];
        size_t n = (size_t)snprintf(prog, sizeof(prog), "program Whole;\nuses ");
        for (size_t u = 0; u < k.nunits; u++)
            n += (size_t)snprintf(prog + n, sizeof(prog) - n, "%s%s",
                                  u ? ", " : "", k.units[u]);
        snprintf(prog + n, sizeof(prog) - n, ";\nbegin\nend Whole.\n");
        limba_luxia_options o = {0};
        o.stdlib_path = dir;
        o.no_external = true;
        lib_diags x = {&k, 3, "the program"};
        limba_luxia_consumer c = {0};
        c.ctx = &x;
        c.diag = lib_diag;
        limba_luxia_compile_text("whole.luxia", prog, strlen(prog), &o, &c,
                                 NULL);
    }
    /* rule 8: each unit alone */
    for (size_t i = 0; i < nf; i++) {
        char path[512];
        snprintf(path, sizeof(path), "%s/%s", dir, files[i]);
        limba_luxia_options o = {0};
        o.stdlib_path = dir;
        lib_diags x = {&k, 8, files[i]};
        limba_luxia_consumer c = {0};
        c.ctx = &x;
        c.diag = lib_diag;
        limba_luxia_compile_file(path, &o, &c, NULL);
        free(files[i]);
    }
    free(k.d);
    free(k.u);
    return k.count;
}

/* the lists of a defective library, from its file lists: "dup Name" and
   "lang Unit.Name" lines */
static void bad_lists(const char *dir, char ***twice, size_t *nt, char ***lang,
                      size_t *nl)
{
    char path[600];
    snprintf(path, sizeof(path), "%s/lists", dir);
    size_t len;
    char *text = slurp(path, &len);
    *twice = *lang = NULL;
    *nt = *nl = 0;
    for (char *line = text ? strtok(text, "\n") : NULL; line;
         line = strtok(NULL, "\n")) {
        bool dup = strncmp(line, "dup ", 4) == 0;
        if (!dup && strncmp(line, "lang ", 5) != 0)
            continue;
        char ***l = dup ? twice : lang;
        size_t *n = dup ? nt : nl;
        *l = realloc(*l, (*n + 1) * sizeof(**l));
        (*l)[(*n)++] = strdup(line + (dup ? 4 : 5));
    }
    free(text);
}

/* D159 in the document: each name of the language of stdlib/ told only
   qualified under its heading */
static int library_doc_qualified(const char *doc, const char *text)
{
    int failures = 0;
    for (size_t l = 0; library_language[l]; l++) {
        char want[256];
        snprintf(want, sizeof(want), "`%s`", library_language[l]);
        const char *h = text;
        bool told = false;
        while ((h = strstr(h, "\n### "))) {
            h += 5;
            const char *eol = strchr(h, '\n');
            const char *next = strstr(h, "\n#");
            if (!eol)
                break;
            const char *w = strstr(h, want);
            if (!w || w > eol)
                continue;
            size_t n = next ? (size_t)(next - eol) : strlen(eol);
            char *body = strndup(eol, n);
            for (char *p = body; *p; p++) /* lines joined, any case */
                *p = (char)(*p >= 'A' && *p <= 'Z' ? *p + 32
                            : *p == '\n'          ? ' '
                                                   : *p);
            told = strstr(body, "solo qualificato") ||
                   strstr(body, "only qualified");
            free(body);
            break;
        }
        if (!told) {
            fprintf(stderr,
                    "test_luxia: library: D159: %s is not told only qualified "
                    "in %s\n",
                    library_language[l], doc);
            failures++;
        }
    }
    return failures;
}

/* the rules of the library (the proposal, § 5): stdlib/ follows them;
   each defective library of tests/units/stdbad breaks one, with the
   messages of its file expected */
static int test_library_rules(unsigned *count)
{
    size_t nt = 0, nl = 0;
    while (library_twice[nt])
        nt++;
    while (library_language[nl])
        nl++;
    char *got = NULL;
    size_t len;
    FILE *out = open_memstream(&got, &len);
    int failures = library_rules("stdlib", library_twice, nt,
                                 library_language, nl, out) != 0;
    fclose(out);
    if (failures)
        fprintf(stderr, "test_luxia: library: stdlib breaks a rule:\n%s", got);
    free(got);
    const char *doc = "doc/luxia-std-0.md";
    char *text = slurp(doc, &len);
    if (!text) {
        doc = "job/docs/libreria_std.md";
        text = slurp(doc, &len);
    }
    if (text)
        failures += library_doc_qualified(doc, text);
    free(text);
    DIR *dd = opendir("tests/units/stdbad");
    struct dirent *e;
    while (dd && (e = readdir(dd))) {
        if (e->d_name[0] == '.')
            continue;
        char dir[512], path[600];
        snprintf(dir, sizeof(dir), "tests/units/stdbad/%s", e->d_name);
        snprintf(path, sizeof(path), "%s/expected", dir);
        char *want = slurp(path, &len);
        char **twice, **lang;
        bad_lists(dir, &twice, &nt, &lang, &nl);
        got = NULL;
        out = open_memstream(&got, &len);
        library_rules(dir, (const char *const *)twice, nt,
                      (const char *const *)lang, nl, out);
        fclose(out);
        if (!want || strcmp(got, want) != 0) {
            fprintf(stderr,
                    "test_luxia: library: %s gives\n%s  expected\n%s", dir,
                    got, want ? want : "(no expected)\n");
            failures++;
        }
        (*count)++;
        for (size_t i = 0; i < nt; i++)
            free(twice[i]);
        for (size_t i = 0; i < nl; i++)
            free(lang[i]);
        free(twice);
        free(lang);
        free(got);
        free(want);
    }
    if (dd)
        closedir(dd);
    else
        failures++;
    return failures;
}

int main(void)
{
    limba_set_program("test_luxia"); /* the prefix of the messages of Limba */
    int failures = test_lexer() + test_report() + test_limit();
    failures += test_parser(expr_cases, COUNT(expr_cases), false, "expression");
    failures +=
        test_parser(program_cases, COUNT(program_cases), true, "program");
    failures += test_sema();
    unsigned programs = 0, runs = 0;
    failures += test_programs("tests/benchmarks", &programs);
    failures += test_programs("tests/run", &runs);
    unsigned ffi = 0;
    failures += test_ffi(&ffi);
    failures += test_run();
    failures += test_consts();
    failures += test_oracle_f32();
    failures += test_units();
    failures += test_files();
    unsigned libnames = 0;
    failures += test_library_names(&libnames);
    unsigned badlibs = 0;
    failures += test_library_rules(&badlibs);
    failures += test_io();
    failures += test_random();
    printf("test_luxia: %zu lexer, %zu expression, %zu program, %zu "
           "semantic, %zu run, %zu const, %zu unit, %zu file and %zu input cases, "
           "%u valid "
           "programs, %u of tests/run, %u calling C, %u names of the "
           "library, %u defective "
           "libraries, report and limit, %d failures\n",
           COUNT(lex_cases), COUNT(expr_cases), COUNT(program_cases),
           COUNT(sema_cases), COUNT(run_cases), COUNT(const_cases),
           COUNT(unit_cases),
           COUNT(file_cases), COUNT(io_cases), programs, runs, ffi, libnames,
           badlibs, failures);
    return failures ? 1 : 0;
}
