#!/bin/sh
# Builds a ten-triple index with qlever-cli and runs the C ABI test against it.
# Usage (from a build directory): sh ../test/c/run.sh
set -e
BUILD="${QLEVER_BUILD:-$(pwd)}"
DIR=$(mktemp -d)
trap 'rm -rf "$DIR"' EXIT
i=0
while [ $i -lt 10 ]; do
  echo "<http://example.org/s$i> <http://example.org/p> <http://example.org/o$i> <http://example.org/g> ." >> "$DIR/data.nq"
  i=$((i + 1))
done
"$BUILD/qlever-cli" build-index "{\"index_name\": \"full\", \"index_directory\": \"$DIR\", \"input_files\": [{\"path\": \"$DIR/data.nq\", \"format\": \"nq\"}]}" > /dev/null 2>&1

# `qlever-cli clone` of an index with an update layer: the renamed IRIs, delta included, are found, the old ones not.
"$BUILD/qlever-cli" build-index "{\"index_name\": \"src\", \"index_directory\": \"$DIR\", \"input_files\": [{\"path\": \"$DIR/data.nq\", \"format\": \"nq\"}]}" > /dev/null 2>&1
"$BUILD/qlever-cli" update "$DIR/src" "INSERT DATA { GRAPH <http://example.org/g> { <http://example.org/s3/extra> <http://example.org/p> <http://example.org/y> } }" > /dev/null 2>&1
test -f "$DIR/src.update-triples"
"$BUILD/qlever-cli" clone "$DIR/src" "$DIR/dst" s3 t3 > "$DIR/clone.json" 2>&1
for key in baseName wordsRenamed wordsMerged triples buildMs; do
  grep -q "\"$key\"" "$DIR/clone.json" || { echo "FAILED: clone output lacks $key" >&2; exit 1; }
done
named() {
  "$BUILD/qlever-cli" query "$DIR/dst" "SELECT ?p WHERE { GRAPH ?g { <http://example.org/$1> ?p ?o } }" tsv 2>/dev/null
}
named t3 | grep -q "<http://example.org/p>" || { echo "FAILED: renamed IRI not found" >&2; exit 1; }
named t3/extra | grep -q "<http://example.org/p>" || { echo "FAILED: renamed delta IRI not found" >&2; exit 1; }
if named s3 | grep -q "<http://example.org/p>"; then echo "FAILED: old IRI still found" >&2; exit 1; fi
if named s3/extra | grep -q "<http://example.org/p>"; then echo "FAILED: old delta IRI still found" >&2; exit 1; fi
echo "qlever-cli clone: passed" >&2

"$BUILD/qlever_c_test" "$DIR/full" "$DIR"
