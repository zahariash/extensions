# FTS extension

Full text search with BM25 scores over the `STRING` properties of a node table.

```cypher
LOAD EXTENSION fts;
CALL CREATE_FTS_INDEX('Doc', 'idx', ['title', 'body'], tokenizer := 'unicode');
CALL QUERY_FTS_INDEX('Doc', 'idx', 'graph database') RETURN node.id, score ORDER BY score DESC;
CALL DROP_FTS_INDEX('Doc', 'idx');
```

## Options of CREATE_FTS_INDEX

| Option | Default | Works with | Description |
|---|---|---|---|
| `tokenizer` | `'simple'` | | how text is split into words, see below |
| `stemmer` | `'english'` | all tokenizers | reduces words to a stem, so that "running" and "runs" match; `'none'` keeps words as written |
| `stopwords` | English list | all tokenizers | a node table with one `STRING` column, or a file, with words to leave out |
| `ignore_pattern` | digits and ASCII punctuation; nothing for `unicode` | all tokenizers | a regular expression for text that is replaced with a space before splitting |
| `token_chars` | none | `unicode` | punctuation and symbols that join two words |
| `strip_accents` | `false` | `unicode` | makes "cafe" find "café" |
| `keep_original` | `false` | `unicode`, with a stemmer | also stores every word as written, see below |
| `jieba_dict_dir` | bundled dictionary | `jieba` | directory with the jieba dictionary files |

An option that needs another tokenizer is an error, except `jieba_dict_dir`, which other tokenizers ignore.

`CALL SHOW_INDEXES() RETURN *;` shows the options of an index in the column `index_definition`, as the statement that creates it. Options with their default value are left out, except `stemmer` and `stopwords`. The column is empty while the extension is not loaded.

## Tokenizers

| Tokenizer | Splits | Use it for |
|---|---|---|
| `simple` | on the space character, after `ignore_pattern` | existing indexes; newlines, tabs and typographic quotes stay inside words, and numbers are removed |
| `unicode` | into runs of Unicode letters, marks and numbers | text in languages that separate words |
| `jieba` | with a dictionary | Chinese |

With `unicode`:

- A character in `token_chars` joins the words on both sides: with `'-+'`, "gpt-4" is one word. `+` and `#` can also end a word ("c++").
- Words are lower-cased. Both Unicode encodings of an accented letter are the same word, and invisible characters such as soft hyphens are ignored.
- An apostrophe splits a word ("don't" becomes "don" and "t") unless `token_chars` has `'`, which also stands for the typographic one.
- `strip_accents` changes Latin and Greek letters: "é" becomes "e", and letters with a stroke lose it ("ø" becomes "o"). "æ", "œ", "ß" and the marks of other scripts stay.
- `strip_accents` works before the stemmer, so a word is always found without its accents. In exchange, stemmers of languages with many accents group fewer forms: with `'french'`, about 86% of the other forms of an accented word are still found.
- Text without spaces between words, such as Chinese or Japanese, stays one word.
- In versions 0.24.0 and 0.24.1, searching such an index is an error, and so is inserting, updating or deleting indexed text of its table until the index is dropped. An `EXPORT DATABASE` made there can be imported in newer versions.

## Keeping the original words

An index with a stemmer stores "running" only as `run`, so the wildcard `runn*` finds nothing. With `keep_original := true` it also stores the word as written:

```cypher
CALL CREATE_FTS_INDEX('Doc', 'idx', ['body'], tokenizer := 'unicode', keep_original := true);
```

- **It works only with `tokenizer := 'unicode'`** and a stemmer. With `simple`, `jieba` or `stemmer := 'none'` it is an error. An index without a stemmer already stores words as written.
- The index gets larger, by about a third for English text.
- Searches without wildcards give the same scores as without the option. The boolean syntax adds to the score of documents that have the word as written.

## Options of QUERY_FTS_INDEX

| Option | Default | Description |
|---|---|---|
| `conjunctive` | `false` | whether a document needs all words instead of one |
| `top` | all | the number of best documents to return |
| `k`, `b` | 1.2, 0.75 | BM25 parameters |
| `syntax` | `'plain'` | `'boolean'` for the syntax below |

`*` and `?` in a word are wildcards in the plain syntax, which ignores all operators.

`top` picks the best documents before a `WHERE` that follows. To filter, leave it out and use `ORDER BY score DESC LIMIT n`.

## Boolean syntax

```cypher
CALL QUERY_FTS_INDEX('Doc', 'idx', '+graph -theory', syntax := 'boolean') RETURN node.id, score;
```

| Query | Finds | Needs |
|---|---|---|
| `graph database` | either word, or both with `conjunctive := true` | |
| `+graph database` | "graph"; "database" adds to the score | |
| `graph -theory`, `graph AND NOT theory` | "graph" without "theory" | |
| `(graph OR network) AND storage` | groups; mixing `AND` and `OR` needs parentheses | |
| `"graph database"` | these words next to each other in one property, compared before stemming | |
| `data*` | words that start with "data"; at least 2 characters | `keep_original` or `stemmer := 'none'` to find every word |
| `databse~1`, `databse~2` | words with up to 1 or 2 typos; at least 3 or 6 characters | `keep_original` or `stemmer := 'none'` |

A query that is not supported or can be read in two ways is an error that says where the problem is.

- `AND`, `OR` and `NOT` must be in upper case. Lower-case `and` and `or` are ordinary words; `not` is an error.
- `+` and `-` must be directly before a word, phrase or parenthesis. Inside a word ("gpt-4") they are not operators.
- A group has `AND` or `OR` between all its words or none. An excluded word cannot be next to `OR`; `a OR b -c` excludes c from both.
- Stopwords are left out. Requiring or excluding one, or a phrase of stopwords only, is an error.
- A word that the tokenizer splits, such as "node.js", needs all its parts.
- A phrase ignores case and punctuation but includes stopwords. `*` and `~` have no meaning in it.
- `~` works on one word; swapping two neighboring letters is one typo.
- A prefix or a word with typos scores as one word, and a repeated word counts once. With `keep_original`, documents that have a word as written score higher.
- `?` is not a wildcard, and `*` works only at the end of a word.
- There is no search in a single property (`title:graph`), and there are no boosts, ranges or regular expressions. Text that looks like one can be searched for in double quotes.

## FTS_EXPLAIN

```cypher
CALL FTS_EXPLAIN('Doc', 'idx', 'graph AND databse') RETURN *;
```

Shows how a query in the boolean syntax was read. It takes the same options as `QUERY_FTS_INDEX`; of these, `conjunctive` matters. The first row is the whole query, the others are its words, prefixes and phrases:

| Column | Content |
|---|---|
| `part` | the query, or a part of it |
| `terms` | what is searched for in the index |
| `documents` | the number of documents that match |
| `note` | "excluded", or why a part is ignored |
| `similar` | indexed words similar to one that no document has; they can be used in a query as they are |

If the database has a macro named `FTS_EXPLAIN` when the extension is loaded, the macro is kept and this function is not available.
