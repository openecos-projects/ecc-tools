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

%token <std::string> MASKS MASK_COUNT WIDTH1 ER_TABLE VIA_COVERAGE
%token <std::string> FLAG "layer flag"
%type <Document> statements layer_fields er_rows coverage_ranges coverage_modes mask_groups
%type <Field> unbraced_table mask_group mask_pairs mask_count coverage_mode
%type <std::vector<std::string>> mode_options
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
| NAMED EQUAL reference
    {
      if (upper($1) != "DIELECTRIC") {
        driver.fail(@1, "expected a named layer block");
        YYABORT;
      }
      $$.key = upper($1); $$.reference = std::move($3); $$.position = @1.begin;
    }
| WIDTH1 EQUAL number block
    { $$ = std::move($4); $$.key = upper($1); $$.width = $3; $$.position = @1.begin; }
| ER_TABLE LBRACE er_rows RBRACE
    { $$.key = upper($1); $$.children = std::move($3); $$.position = @1.begin; $$.is_block = true; }
| VIA_COVERAGE LBRACE coverage_ranges RBRACE
    { $$.key = upper($1); $$.children = std::move($3); $$.position = @1.begin; $$.is_block = true; }
| TECHNOLOGY optional_equal name
    { $$.key = upper($1); $$.reference = std::move($3); $$.position = @1.begin; }
| WORD EQUAL number
    { $$.key = upper($1); $$.values.push_back($3); $$.position = @1.begin; }
| WORD EQUAL reference
    { $$.key = upper($1); $$.reference = std::move($3); $$.position = @1.begin; }
| WORD optional_equal block
    { $$ = std::move($3); $$.key = upper($1); $$.position = @1.begin; }
| WORD optional_equal parenthesized
    { $$.key = upper($1); $$.values = std::move($3); $$.position = @1.begin; $$.is_tuple = true; }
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

unbraced_table:
  TABLE mask_count mask_groups
    {
      $$.key = upper($1); $$.position = @1.begin; $$.is_block = true;
      $$.children = std::move($3); $$.children.insert($$.children.begin(), std::move($2));
    }
| TABLE modifiers mask_count mask_groups
    {
      $$.key = upper($1); $$.position = @1.begin; $$.is_block = true;
      $$.modifiers = std::move($2);
      $$.children = std::move($4); $$.children.insert($$.children.begin(), std::move($3));
    }
;

mask_count:
  MASK_COUNT EQUAL number
    { $$.key = upper($1); $$.position = @1.begin; $$.values.push_back($3); }
;

mask_groups:
  mask_group { $$.push_back(std::move($1)); }
| mask_groups mask_group { $$ = std::move($1); $$.push_back(std::move($2)); }
;

mask_group:
  mask_pairs block
    {
      $$ = std::move($2); $$.key = "MASKS"; $$.position = @1.begin;
      $$.mask_pairs = std::move($1.mask_pairs);
    }
;

mask_pairs:
  MASKS LPAREN number COMMA number RPAREN { $$.mask_pairs.emplace_back($3, $5); }
| mask_pairs LPAREN number COMMA number RPAREN { $$ = std::move($1); $$.mask_pairs.emplace_back($3, $5); }
;

er_rows:
  %empty { $$ = {}; }
| er_rows LPAREN reference optional_comma number RPAREN
    {
      $$ = std::move($1);
      auto& row = $$.emplace_back();
      row.key = std::move($3); row.values.push_back($5); row.position = @3.begin;
    }
;

optional_comma:
  %empty
| COMMA
;

coverage_ranges:
  %empty { $$ = {}; }
| coverage_ranges WORD numeric_group LBRACE coverage_modes RBRACE
    {
      $$ = std::move($1);
      auto& range = $$.emplace_back();
      range.key = upper($2); range.position = @2.begin;
      range.values = std::move($3); range.children = std::move($5);
    }
;

coverage_modes:
  %empty { $$ = {}; }
| coverage_modes coverage_mode { $$ = std::move($1); $$.push_back(std::move($2)); }
;

coverage_mode:
  WORD mode_options block
    { $$ = std::move($3); $$.key = upper($1); $$.position = @1.begin; $$.modifiers = std::move($2); }
;

mode_options:
  %empty { $$ = {}; }
| mode_options WORD { $$ = std::move($1); $$.push_back(upper($2)); }
;

// Only direct layer properties can be bare flags. The layer builders
// distinguish IS_CONFORMAL on a dielectric from IS_PLANAR on a conductor.
layer_fields:
  %empty { $$ = {}; }
| layer_fields statement { $$ = std::move($1); $$.push_back(std::move($2)); }
| layer_fields unbraced_table { $$ = std::move($1); $$.push_back(std::move($2)); }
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
  LBRACE content RBRACE { $$ = std::move($2); $$.is_block = true; }
;

table_block:
  LBRACE table_content RBRACE { $$ = std::move($2); $$.is_block = true; }
;

modifiers:
  MODIFIER { $$.push_back(upper($1)); }
| modifiers MODIFIER { $$ = std::move($1); $$.push_back(upper($2)); }
;

content:
  %empty { $$ = {}; }
| content statement { $$ = std::move($1); $$.children.push_back(std::move($2)); }
| content mask_count { $$ = std::move($1); $$.children.push_back(std::move($2)); }
| content mask_group { $$ = std::move($1); $$.children.push_back(std::move($2)); }
| content number { $$ = std::move($1); $$.values.push_back($2); }
| content numeric_group { $$ = std::move($1); $$.row_sizes.push_back($2.size()); $$.values.insert($$.values.end(), $2.begin(), $2.end()); }
| content COMMA { $$ = std::move($1); }
;

table_content:
  %empty { $$ = {}; }
| table_content statement { $$ = std::move($1); $$.children.push_back(std::move($2)); }
| table_content mask_count { $$ = std::move($1); $$.children.push_back(std::move($2)); }
| table_content mask_group { $$ = std::move($1); $$.children.push_back(std::move($2)); }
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
| MASKS      { $$ = std::move($1); }
| MASK_COUNT { $$ = std::move($1); }
| WIDTH1     { $$ = std::move($1); }
| ER_TABLE   { $$ = std::move($1); }
| VIA_COVERAGE { $$ = std::move($1); }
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
