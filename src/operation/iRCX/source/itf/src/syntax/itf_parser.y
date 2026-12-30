%skeleton "lalr1.cc"
%require "3.7"
%define api.namespace {ircx::itf::detail}
%define api.parser.class {Parser}
%define api.value.type variant
%define api.token.constructor
%define api.location.type {ircx::itf::detail::SourceRange}
%define parse.error detailed
%define parse.lac full
%locations
%expect 0

%code requires {
  #include "Driver.hpp"
  typedef void* yyscan_t;
}

%code {
  ircx::itf::detail::Parser::symbol_type ircx_itf_lex(yyscan_t scanner);
  #define yylex ircx_itf_lex
}

%parse-param {Driver& driver} {yyscan_t scanner}
%lex-param {yyscan_t scanner}
%initial-action { @$.begin = driver.cursor; @$.end = driver.cursor; }

%token END 0 "end of file"
%token <std::string> WORD "field or identifier"
%token <std::string> STRING "quoted name"
%token <std::string> NUMBER "number"
%token <std::string> NAMED "named block"
%token <std::string> TECHNOLOGY "TECHNOLOGY"
%token <std::string> TABLE "effect table"
%token <std::string> MODIFIER "effect modifier"
%token LBRACE "{" RBRACE "}" LPAREN "(" RPAREN ")" EQUAL "=" COMMA ","

%token <std::string> FLAG "layer flag"
%type <Document> statements layer_fields
%type <Field> statement content table_content block table_block
%type <std::vector<std::string>> modifiers
%type <std::vector<Quantity>> numeric_items numeric_group parenthesized
%type <Quantity> number
%type <std::string> name reference

%start document

%%

document:
  statements { driver.document = std::move($1); }
;

statements:
  %empty { $$ = {}; }
| statements statement { $$ = std::move($1); $$.push_back(std::move($2)); }
;

statement:
  NAMED name LBRACE layer_fields RBRACE
    { $$.key = upper($1); $$.name = std::move($2); $$.children = std::move($4); $$.position = @1.begin; }
| TECHNOLOGY optional_equal name
    { $$.key = upper($1); $$.reference = std::move($3); $$.position = @1.begin; }
| WORD EQUAL number
    { $$.key = upper($1); $$.values.push_back($3); $$.position = @1.begin; }
| WORD EQUAL reference
    { $$.key = upper($1); $$.reference = std::move($3); $$.position = @1.begin; }
| WORD optional_equal block
    { $$ = std::move($3); $$.key = upper($1); $$.position = @1.begin; }
| WORD optional_equal parenthesized
    { $$.key = upper($1); $$.values = std::move($3); $$.position = @1.begin; }
| WORD modifiers block
    { $$ = std::move($3); $$.key = upper($1); $$.modifiers = std::move($2); $$.position = @1.begin; }
| TABLE optional_equal table_block
    { $$ = std::move($3); $$.key = upper($1); $$.position = @1.begin; }
| TABLE modifiers table_block
    {
      $$ = std::move($3);
      $$.key = upper($1);
      $$.position = @1.begin;
      $$.modifiers.insert($$.modifiers.begin(), $2.begin(), $2.end());
    }
;

// Only direct layer properties can be bare flags. The layer builders
// distinguish IS_CONFORMAL on a dielectric from IS_PLANAR on a conductor.
layer_fields:
  %empty { $$ = {}; }
| layer_fields statement { $$ = std::move($1); $$.push_back(std::move($2)); }
| layer_fields FLAG
    {
      $$ = std::move($1);
      auto& flag = $$.emplace_back();
      flag.key = upper($2);
      flag.position = @2.begin;
    }
| layer_fields COMMA { $$ = std::move($1); }
;

optional_equal:
  %empty
| EQUAL
;

block:
  LBRACE content RBRACE { $$ = std::move($2); }
;

table_block:
  LBRACE table_content RBRACE { $$ = std::move($2); }
;

modifiers:
  MODIFIER { $$.push_back(upper($1)); }
| modifiers MODIFIER { $$ = std::move($1); $$.push_back(upper($2)); }
;

content:
  %empty { $$ = {}; }
| content statement { $$ = std::move($1); $$.children.push_back(std::move($2)); }
| content number { $$ = std::move($1); $$.values.push_back($2); }
| content numeric_group { $$ = std::move($1); $$.values.insert($$.values.end(), $2.begin(), $2.end()); }
| content COMMA { $$ = std::move($1); }
;

table_content:
  %empty { $$ = {}; }
| table_content statement { $$ = std::move($1); $$.children.push_back(std::move($2)); }
| table_content MODIFIER { $$ = std::move($1); $$.modifiers.push_back(upper($2)); }
| table_content COMMA { $$ = std::move($1); }
;

numeric_group:
  parenthesized { $$ = std::move($1); }
| LBRACE numeric_items RBRACE { $$ = std::move($2); }
;

parenthesized:
  LPAREN numeric_items RPAREN { $$ = std::move($2); }
;

numeric_items:
  %empty { $$ = {}; }
| numeric_items number { $$ = std::move($1); $$.push_back($2); }
| numeric_items numeric_group { $$ = std::move($1); $$.insert($$.end(), $2.begin(), $2.end()); }
| numeric_items COMMA { $$ = std::move($1); }
;

number:
  NUMBER
    {
      auto parsed = driver.number($1, @1);
      if (!parsed) YYABORT;
      $$ = *parsed;
    }
;

// Reserved words are valid as names/references; keep their original spelling.
name:
  reference
    { $$ = std::move($1); }
| NUMBER
    { $$ = std::move($1); }
;

reference:
  WORD       { $$ = std::move($1); }
| STRING     { $$ = std::move($1); }
| FLAG       { $$ = std::move($1); }
| NAMED      { $$ = std::move($1); }
| TECHNOLOGY { $$ = std::move($1); }
| TABLE      { $$ = std::move($1); }
| MODIFIER   { $$ = std::move($1); }
;

%%

void ircx::itf::detail::Parser::error(const location_type& range, const std::string& message)
{
  driver.fail(range, message);
}
