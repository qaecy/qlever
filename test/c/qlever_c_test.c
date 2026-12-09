/*  Copyright 2026 Qaecy.

    You may not use this file except in compliance with the Apache 2.0 License,
    which can be found in the `LICENSE` file at the root of the QLever project.

    The C ABI exercised from C: `qlever_c_test <index base name> <scratch dir>`
    against an index of ten triples in <http://example.org/g> (see `run.sh`).
*/

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "libqlever/c/qlever.h"

static int failures = 0;

#define CHECK(condition, what)                                   \
  do {                                                           \
    if (!(condition)) {                                          \
      fprintf(stderr, "FAILED: %s (line %d)\n", what, __LINE__); \
      failures++;                                                \
    }                                                            \
  } while (0)

typedef struct {
  char data[1 << 16];
  size_t length;
  int chunks;
  int stop_after;
} buffer;

static int collect(void* context, const char* data, size_t length) {
  buffer* b = (buffer*)context;
  size_t room = sizeof(b->data) - 1 - b->length;
  size_t taken = length < room ? length : room;
  memcpy(b->data + b->length, data, taken);
  b->length += taken;
  b->data[b->length] = '\0';
  b->chunks++;
  return b->stop_after > 0 && b->chunks >= b->stop_after;
}

static qlever_status ask(const qlever_engine* engine, const char* sparql,
                         const char* format, buffer* out, char** error) {
  out->length = 0;
  out->chunks = 0;
  out->data[0] = '\0';
  return qlever_query(engine, sparql, strlen(sparql), format, 0, collect, out,
                      error);
}

static const char* COUNT =
    "SELECT (COUNT(*) AS ?n) WHERE { GRAPH ?g { ?s ?p ?o } }";

static int counted(const qlever_engine* engine, int expected) {
  buffer out = {0};
  char needle[64];
  snprintf(needle, sizeof(needle), "\"value\":\"%d\"", expected);
  qlever_status status = ask(engine, COUNT, "sparql-json", &out, NULL);
  return status == QLEVER_OK && strstr(out.data, needle) != NULL;
}

static int first_value(const qlever_engine* engine, const char* sparql) {
  buffer out = {0};
  if (ask(engine, sparql, "sparql-json", &out, NULL) != QLEVER_OK) return -1;
  const char* at = strstr(out.data, "\"value\":\"");
  return at == NULL ? -1 : atoi(at + strlen("\"value\":\""));
}

static int rows(const qlever_engine* engine, const char* sparql) {
  buffer out = {0};
  if (ask(engine, sparql, "tsv", &out, NULL) != QLEVER_OK) return -1;
  int lines = 0;
  for (const char* at = out.data; *at != '\0'; at++) lines += *at == '\n';
  return lines - 1;
}

static int files_with_prefix(const char* directory, const char* prefix) {
  DIR* dir = opendir(directory);
  if (dir == NULL) return -1;
  int found = 0;
  for (struct dirent* entry = readdir(dir); entry != NULL;
       entry = readdir(dir)) {
    found += strncmp(entry->d_name, prefix, strlen(prefix)) == 0;
  }
  closedir(dir);
  return found;
}

int main(int argc, char** argv) {
  if (argc != 3) {
    fprintf(stderr, "usage: %s <index base name> <scratch dir>\n", argv[0]);
    return 2;
  }
  const char* base = argv[1];
  char path[4096];
  char* error = NULL;
  char* json = NULL;
  qlever_engine* engine = NULL;
  buffer out = {0};

  CHECK(qlever_abi_version() == 2, "the ABI version is 2");

  CHECK(qlever_open("/nonexistent/index", 1.0, 1, &engine, &error) ==
            QLEVER_FAILED,
        "a missing index fails to open");
  CHECK(error != NULL && strlen(error) > 0, "with a message");
  qlever_free(error);
  error = NULL;

  CHECK(qlever_open(base, 1.0, 1, &engine, &error) == QLEVER_OK,
        "the index opens");
  CHECK(counted(engine, 10), "it holds ten triples");

  CHECK(ask(engine,
            "SELECT ?s WHERE { GRAPH ?g { ?s ?p ?o } } ORDER BY ?s LIMIT 1",
            "tsv", &out, NULL) == QLEVER_OK &&
            strstr(out.data, "<http://example.org/s0>") != NULL,
        "a query answers in TSV");
  CHECK(ask(engine, "CONSTRUCT { ?s ?p ?o } WHERE { GRAPH ?g { ?s ?p ?o } }",
            "csv", &out, &error) == QLEVER_INVALID,
        "a CONSTRUCT cannot answer as CSV");
  qlever_free(error);
  error = NULL;
  CHECK(ask(engine, "SELECT * WHERE { not sparql", "", &out, &error) ==
            QLEVER_INVALID,
        "a query that does not parse is invalid");
  qlever_free(error);
  error = NULL;

  buffer stopping = {0};
  stopping.stop_after = 1;
  const char* all = "SELECT ?s WHERE { GRAPH ?g { ?s ?p ?o } }";
  CHECK(qlever_query(engine, all, strlen(all), "tsv", 0, collect, &stopping,
                     &error) == QLEVER_STOPPED,
        "a sink stops its query");
  qlever_free(error);
  error = NULL;

  const char* insert =
      "INSERT DATA { GRAPH <http://example.org/g> { <http://example.org/x> "
      "<http://example.org/p> <http://example.org/y> } }";
  CHECK(qlever_update(engine, insert, strlen(insert), &json, &error) ==
                QLEVER_OK &&
            strstr(json, "\"after\"") != NULL,
        "an update reports its counts");
  qlever_free(json);
  json = NULL;
  CHECK(counted(engine, 11), "the update is seen");

  snprintf(path, sizeof(path), "%s/add.nt", argv[2]);
  FILE* file = fopen(path, "w");
  fprintf(file,
          "<http://example.org/a> <http://example.org/p> "
          "<http://example.org/b> .\n");
  fprintf(file,
          "<http://example.org/c> <http://example.org/p> "
          "<http://example.org/d> .\n");
  fclose(file);
  CHECK(qlever_write_file(engine, path, "nt", "http://example.org/g", 0, &json,
                          &error) == QLEVER_OK,
        "a file is written into a graph");
  qlever_free(json);
  json = NULL;
  CHECK(counted(engine, 13), "the file's triples are seen");
  CHECK(qlever_counts(engine, &json, &error) == QLEVER_OK &&
            strstr(json, "\"inserted\":3") != NULL,
        "the delta counts three insertions");
  qlever_free(json);
  json = NULL;

  CHECK(qlever_rebuild(engine, "bogus", &json, &error) == QLEVER_INVALID,
        "an unknown keep-previous policy is refused");
  qlever_free(error);
  error = NULL;
  CHECK(qlever_rebuild(engine, "none", &json, &error) == QLEVER_OK,
        "a rebuild merges the delta");
  qlever_free(json);
  json = NULL;
  CHECK(counted(engine, 13), "nothing is lost by the rebuild");

  const char* view =
      "SELECT ?s ?o WHERE { GRAPH ?g { ?s <http://example.org/p> ?o } }";
  CHECK(qlever_write_view(engine, "pairs", view, strlen(view), &error) ==
            QLEVER_OK,
        "a view is written");
  CHECK(qlever_load_view(engine, "pairs", &error) == QLEVER_OK, "and loaded");
  const char* limited =
      "SELECT ?s ?o WHERE { GRAPH ?g { ?s <http://example.org/p> ?o } } LIMIT "
      "1";
  CHECK(qlever_write_view(engine, "first", limited, strlen(limited), &error) ==
            QLEVER_INVALID,
        "a view the engine refuses to materialize is invalid");
  qlever_free(error);
  error = NULL;

  const char* total =
      "SELECT (COUNT(DISTINCT ?s) AS ?n) WHERE { GRAPH ?g { ?s "
      "<http://example.org/p> ?o } }";
  const char* by_name =
      "PREFIX view: <https://qlever.cs.uni-freiburg.de/materializedView/> "
      "SELECT ?n WHERE { SERVICE view:total { _:b view:column-n ?n } }";
  CHECK(qlever_write_view(engine, "total", total, strlen(total), &error) ==
            QLEVER_OK,
        "a count view is written");
  CHECK(qlever_load_view(engine, "total", &error) == QLEVER_OK, "and loaded");
  int before = first_value(engine, by_name);
  CHECK(before > 0, "reading it by name answers the count");

  const char* pairs_text =
      "SELECT ?s ?o WHERE { GRAPH ?g { ?s <http://example.org/p> ?o } }";
  int pairs_before = rows(engine, pairs_text);
  CHECK(pairs_before > 0, "the query a loaded view covers answers rows");

  const char* add =
      "INSERT DATA { GRAPH <http://example.org/g> { <http://example.org/new> "
      "<http://example.org/p> <http://example.org/o> } }";
  CHECK(qlever_update(engine, add, strlen(add), &json, &error) == QLEVER_OK,
        "a subject is inserted");
  qlever_free(json);
  json = NULL;
  CHECK(first_value(engine, total) == before + 1,
        "the view's own query sees the insert, not the stored count");
  CHECK(first_value(engine, by_name) == before,
        "reading the view by name still answers its stored count");

  CHECK(rows(engine, pairs_text) == pairs_before + 1,
        "the query a loaded view covers sees the insert");

  const char* remove =
      "DELETE DATA { GRAPH <http://example.org/g> { <http://example.org/s0> "
      "<http://example.org/p> <http://example.org/o0> . "
      "<http://example.org/s1> <http://example.org/p> <http://example.org/o1> "
      "} }";
  CHECK(
      qlever_update(engine, remove, strlen(remove), &json, &error) == QLEVER_OK,
      "two indexed subjects are deleted");
  qlever_free(json);
  json = NULL;
  CHECK(first_value(engine, total) == before - 1,
        "the view's own query sees the deletes");
  CHECK(first_value(engine, by_name) == before,
        "reading the view by name still answers its stored count after the "
        "deletes");
  CHECK(rows(engine, pairs_text) == pairs_before - 1,
        "the query a loaded view covers sees the deletes");

  char target_base[1024];
  snprintf(target_base, sizeof(target_base), "%s/cloned", argv[2]);
  char refused_base[1024];
  snprintf(refused_base, sizeof(refused_base), "%s/refused", argv[2]);
  CHECK(
      qlever_clone(engine, target_base, "s3", "t3", &json, &error) == QLEVER_OK,
      "an index with a delta layer is cloned under a renamed id");
  char expected_base[1100];
  snprintf(expected_base, sizeof(expected_base), "\"baseName\":\"%s\"",
           target_base);
  CHECK(json != NULL && strstr(json, expected_base) != NULL,
        "the clone reports its base name");
  CHECK(json != NULL && strstr(json, "\"wordsRenamed\":") != NULL,
        "and the words it renamed");
  CHECK(json != NULL && strstr(json, "\"wordsMerged\":") != NULL,
        "and the words it merged");
  CHECK(json != NULL && strstr(json, "\"triples\":12") != NULL,
        "and its triples");
  CHECK(json != NULL && strstr(json, "\"buildMs\":") != NULL,
        "and its build time");
  qlever_free(json);
  json = NULL;
  qlever_engine* clone = NULL;
  CHECK(qlever_open(target_base, 1.0, 1, &clone, &error) == QLEVER_OK,
        "the clone opens");
  CHECK(counted(clone, 12), "it holds the source's triples, delta included");
  CHECK(rows(clone,
             "SELECT * WHERE { GRAPH ?g { <http://example.org/t3> ?p ?o } }") ==
            1,
        "the renamed IRI is found");
  CHECK(rows(clone,
             "SELECT * WHERE { GRAPH ?g { <http://example.org/s3> ?p ?o } }") ==
            0,
        "the old IRI is absent");
  qlever_close(clone);
  clone = NULL;

  CHECK(qlever_clone(engine, target_base, "s3", "t4", &json, &error) ==
            QLEVER_INVALID,
        "a target that exists is refused");
  qlever_free(error);
  error = NULL;
  CHECK(qlever_open(target_base, 1.0, 1, &clone, &error) == QLEVER_OK &&
            counted(clone, 12),
        "the refused existing target still opens with its count");
  CHECK(rows(clone,
             "SELECT * WHERE { GRAPH ?g { <http://example.org/t3> ?p ?o } }") ==
            1,
        "and still holds the renamed IRI");
  qlever_close(clone);
  clone = NULL;
  CHECK(qlever_clone(engine, refused_base, "", "t3", &json, &error) ==
            QLEVER_INVALID,
        "an empty source id is refused");
  qlever_free(error);
  error = NULL;
  CHECK(files_with_prefix(argv[2], "refused") == 0, "and writes nothing");
  CHECK(qlever_clone(engine, refused_base, "s3", "s3", &json, &error) ==
            QLEVER_INVALID,
        "equal ids are refused");
  qlever_free(error);
  error = NULL;
  CHECK(files_with_prefix(argv[2], "refused") == 0, "and writes nothing");

  CHECK(qlever_rebuild(engine, "none", &json, &error) == QLEVER_OK,
        "a rebuild merges the delta again");
  qlever_free(json);
  json = NULL;
  CHECK(qlever_write_view(engine, "total", total, strlen(total), &error) ==
            QLEVER_OK,
        "the count view is rewritten");
  CHECK(qlever_load_view(engine, "total", &error) == QLEVER_OK,
        "and loaded again");
  CHECK(first_value(engine, total) == before - 1,
        "its own query answers the current count at delta 0");
  CHECK(first_value(engine, by_name) == before - 1,
        "and reading it by name answers the same");

  qlever_close(engine);
  engine = NULL;
  CHECK(qlever_open(base, 1.0, 1, &engine, &error) == QLEVER_OK &&
            counted(engine, 12),
        "a reopened index keeps every write");
  qlever_close(engine);
  qlever_close(NULL);
  qlever_free(NULL);

  if (error != NULL) {
    fprintf(stderr, "last error: %s\n", error);
    qlever_free(error);
  }
  fprintf(stderr,
          failures == 0 ? "qlever_c_test: all passed\n"
                        : "qlever_c_test: %d failed\n",
          failures);
  return failures == 0 ? 0 : 1;
}
