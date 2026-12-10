use std::collections::HashSet;

#[test]
fn every_symbol_is_a_qlever_c_function() {
    let names = qlever_embedded::symbols();
    assert_eq!(names.iter().collect::<HashSet<_>>().len(), 12);
    assert!(names.iter().all(|name| name.starts_with("qlever_")));
    assert!(names.contains(&"qlever_clone"));
}
