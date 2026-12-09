// Helpers outside #[test] fns are test code too; clippy's test allowance does not reach them here.
#![allow(clippy::unwrap_used, clippy::expect_used)]

// Against the real libqlever_c and qlever-cli, so these run in the qlever toolchain container (see README.md):
// QLEVER_C_LIBRARY and QLEVER_CLI name them.

use qlever_embedded::{
    Error, KeepPrevious, clone_index, counts, load, load_view, open, query, rebuild, update, write_file, write_view,
};
use std::path::{Path, PathBuf};
use std::sync::Arc;
use std::time::Duration;

fn library() -> Arc<qlever_embedded::Library> {
    Arc::new(load(Path::new(&std::env::var("QLEVER_C_LIBRARY").expect("QLEVER_C_LIBRARY names libqlever_c"))).unwrap())
}

fn index(dir: &Path) -> PathBuf {
    let data: String = (0..10)
        .map(|i| {
            format!(
                "<http://example.org/s{i}> <http://example.org/p> <http://example.org/o{i}> <http://example.org/g> .\n"
            )
        })
        .collect();
    std::fs::write(dir.join("data.nq"), data).unwrap();
    let spec = serde_json::json!({"index_name": "full", "index_directory": dir, "input_files": [{"path": dir.join("data.nq"), "format": "nq"}]});
    let cli = std::env::var("QLEVER_CLI").expect("QLEVER_CLI names qlever-cli");
    let built = std::process::Command::new(cli).arg("build-index").arg(spec.to_string()).output().unwrap();
    assert!(built.status.success(), "{}", String::from_utf8_lossy(&built.stderr));
    dir.join("full")
}

fn answer(
    engine: &qlever_embedded::Engine,
    sparql: &str,
    format: &str,
) -> Result<String, Error> {
    let mut collected = Vec::new();
    query(engine, sparql, format, Some(Duration::from_secs(10)), &mut |chunk: &[u8]| {
        collected.extend_from_slice(chunk);
        true
    })?;
    Ok(String::from_utf8(collected).unwrap())
}

fn count(engine: &qlever_embedded::Engine) -> u64 {
    let answer = answer(engine, "SELECT (COUNT(*) AS ?n) WHERE { GRAPH ?g { ?s ?p ?o } }", "sparql-json").unwrap();
    let parsed: serde_json::Value = serde_json::from_str(&answer).unwrap();
    parsed["results"]["bindings"][0]["n"]["value"].as_str().unwrap().parse().unwrap()
}

#[test]
#[ignore = "needs libqlever_c and qlever-cli: run in the qlever toolchain container"]
fn an_open_index_answers_writes_rebuilds_and_reopens() {
    let dir = tempfile::tempdir().unwrap();
    let base = index(dir.path());
    let library = library();
    let engine = open(&library, &base, 1.0, true).unwrap();
    assert_eq!(count(&engine), 10);
    assert!(
        answer(&engine, "SELECT ?s WHERE { GRAPH ?g { ?s ?p ?o } } ORDER BY ?s LIMIT 1", "tsv")
            .unwrap()
            .contains("<http://example.org/s0>")
    );
    assert!(matches!(
        answer(&engine, "CONSTRUCT { ?s ?p ?o } WHERE { GRAPH ?g { ?s ?p ?o } }", "csv"),
        Err(Error::Invalid(_))
    ));
    assert!(matches!(answer(&engine, "SELECT * WHERE { not sparql", ""), Err(Error::Invalid(_))));
    let stopped = query(&engine, "SELECT ?s WHERE { GRAPH ?g { ?s ?p ?o } }", "tsv", None, &mut |_: &[u8]| false);
    assert_eq!(stopped, Err(Error::Stopped));
    let updated = update(&engine, "INSERT DATA { GRAPH <http://example.org/g> { <http://example.org/x> <http://example.org/p> <http://example.org/y> } }").unwrap();
    assert_eq!(updated["after"]["inserted"], 1);
    std::fs::write(
        dir.path().join("add.nt"),
        "<http://example.org/a> <http://example.org/p> <http://example.org/b> .\n",
    )
    .unwrap();
    write_file(&engine, &dir.path().join("add.nt"), "nt", Some("http://example.org/g"), false).unwrap();
    assert_eq!(counts(&engine).unwrap()["delta"]["inserted"], 2);
    assert_eq!(count(&engine), 12);
    rebuild(&engine, KeepPrevious::None).unwrap();
    assert_eq!(count(&engine), 12);
    write_view(&engine, "pairs", "SELECT ?s ?o WHERE { GRAPH ?g { ?s <http://example.org/p> ?o } }").unwrap();
    let limited = "SELECT ?s ?o WHERE { GRAPH ?g { ?s <http://example.org/p> ?o } } LIMIT 1";
    assert!(matches!(write_view(&engine, "first", limited), Err(Error::Invalid(_))));
    drop(engine);
    assert_eq!(count(&open(&library, &base, 1.0, true).unwrap()), 12);
}

fn first_number(
    engine: &qlever_embedded::Engine,
    sparql: &str,
) -> u64 {
    let parsed: serde_json::Value = serde_json::from_str(&answer(engine, sparql, "sparql-json").unwrap()).unwrap();
    parsed["results"]["bindings"][0]["n"]["value"].as_str().unwrap().parse().unwrap()
}

#[test]
#[ignore = "needs libqlever_c and qlever-cli: run in the qlever toolchain container"]
fn a_loaded_view_does_not_answer_its_own_query_once_the_index_has_delta_triples() {
    let dir = tempfile::tempdir().unwrap();
    let library = library();
    let engine = open(&library, &index(dir.path()), 1.0, true).unwrap();
    let total = "SELECT (COUNT(DISTINCT ?s) AS ?n) WHERE { GRAPH ?g { ?s <http://example.org/p> ?o } }";
    let by_name = "PREFIX view: <https://qlever.cs.uni-freiburg.de/materializedView/> SELECT ?n WHERE { SERVICE view:total { _:b view:column-n ?n } }";
    write_view(&engine, "total", total).unwrap();
    load_view(&engine, "total").unwrap();
    assert_eq!(first_number(&engine, by_name), 10);
    update(&engine, "INSERT DATA { GRAPH <http://example.org/g> { <http://example.org/new> <http://example.org/p> <http://example.org/o> } }").unwrap();
    assert_eq!(first_number(&engine, total), 11);
    assert_eq!(first_number(&engine, by_name), 10);
}

#[test]
#[ignore = "needs libqlever_c and qlever-cli: run in the qlever toolchain container"]
fn an_open_index_clones_under_a_renamed_id() {
    let dir = tempfile::tempdir().unwrap();
    let library = library();
    let engine = open(&library, &index(dir.path()), 1.0, true).unwrap();
    update(&engine, "INSERT DATA { GRAPH <http://example.org/g> { <http://example.org/s3/extra> <http://example.org/p> <http://example.org/y> } }").unwrap();
    let target = dir.path().join("cloned");
    let cloned = clone_index(&engine, &target, "s3", "t3").unwrap();
    let keys: std::collections::BTreeSet<&str> = cloned.as_object().unwrap().keys().map(String::as_str).collect();
    assert_eq!(keys, ["baseName", "buildMs", "triples", "wordsMerged", "wordsRenamed"].into_iter().collect());
    assert_eq!(cloned["baseName"], target.to_str().unwrap());
    assert_eq!(cloned["triples"], 11);
    assert!(cloned["wordsRenamed"].as_u64().unwrap() > 0);
    assert!(cloned["wordsMerged"].is_u64());
    assert!(cloned["buildMs"].is_u64());
    let copy = open(&library, &target, 1.0, true).unwrap();
    assert_eq!(count(&copy), 11);
    let named = |id: &str| format!("SELECT ?p WHERE {{ GRAPH ?g {{ <http://example.org/{id}> ?p ?o }} }}");
    assert!(answer(&copy, &named("t3"), "tsv").unwrap().contains("<http://example.org/p>"));
    assert!(!answer(&copy, &named("s3"), "tsv").unwrap().contains("<http://example.org/p>"));
    assert!(answer(&copy, &named("t3/extra"), "tsv").unwrap().contains("<http://example.org/p>"));
    assert!(!answer(&copy, &named("s3/extra"), "tsv").unwrap().contains("<http://example.org/p>"));
    drop(copy);

    let files_at = |name: &str| {
        std::fs::read_dir(dir.path())
            .unwrap()
            .filter(|entry| entry.as_ref().unwrap().file_name().to_string_lossy().starts_with(name))
            .count()
    };
    assert!(matches!(clone_index(&engine, &target, "s3", "t4"), Err(Error::Invalid(_))));
    assert_eq!(count(&open(&library, &target, 1.0, true).unwrap()), 11);
    let other = dir.path().join("other");
    assert!(matches!(clone_index(&engine, &other, "s3", "s3"), Err(Error::Invalid(_))));
    assert_eq!(files_at("other"), 0);
    assert!(matches!(clone_index(&engine, &other, "", "t3"), Err(Error::Invalid(_))));
    assert_eq!(files_at("other"), 0);
}

#[test]
#[ignore = "needs libqlever_c and qlever-cli: run in the qlever toolchain container"]
fn a_missing_index_fails_to_open_with_a_message() {
    let opened = open(&library(), Path::new("/nonexistent/full"), 1.0, true);
    assert!(matches!(opened, Err(Error::Failed(m)) if !m.is_empty()));
}

#[test]
fn a_library_that_is_not_there_is_a_load_error() {
    assert!(matches!(load(Path::new("/nonexistent/libqlever_c.so")), Err(Error::Load(_))));
}

#[test]
#[ignore = "needs libqlever_c and qlever-cli: run in the qlever toolchain container"]
// A library built without PIC writes the host's TLS, so a thread exit after loading it aborts.
fn a_thread_that_loaded_the_library_exits_cleanly() {
    assert!(std::thread::spawn(library).join().is_ok());
    assert!(std::thread::spawn(|| ()).join().is_ok());
}
