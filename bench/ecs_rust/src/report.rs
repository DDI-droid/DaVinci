//! Turns run.sh's log into Markdown: the best p50 of each contender, the checks against our store, and every variant.
//! A number counts only when the checks its workload depends on equal our store's.

use std::collections::BTreeMap;

#[derive(Default)]
struct Run {
    contender: String,
    mode: String,
    n: u64,
    depth: u32,
    values: BTreeMap<String, f64>,
    checks: BTreeMap<String, String>,
}

impl Run {
    fn board(&self) -> (&str, u64, u32) {
        (&self.mode, self.n, self.depth)
    }
}

/// One step of `cpp/split.cpp`: the best p50 over the rounds.
struct Part {
    what: String,
    step: String,
    n: u64,
    us: f64,
}

fn parts(log: &str) -> Vec<Part> {
    let mut parts: Vec<Part> = Vec::new();
    for line in log.lines().filter_map(|l| l.strip_prefix("PART ")) {
        let [what, n, us, step] = line.splitn(4, ' ').collect::<Vec<_>>().try_into().unwrap();
        let (n, us) = (n.parse().unwrap(), us.parse().unwrap());
        match parts.iter_mut().find(|p| p.what == what && p.step == step && p.n == n) {
            Some(part) => part.us = part.us.min(us),
            None => parts.push(Part { what: what.into(), step: step.into(), n, us }),
        }
    }
    parts
}

/// `RUN bevy/batch main 1000000 1` opens a run; RESULT, SCALAR and CHECK lines belong to the last one opened.
fn parse(log: &str) -> Vec<Run> {
    let mut runs: Vec<Run> = Vec::new();
    for line in log.lines() {
        let words: Vec<&str> = line.split_whitespace().collect();
        match words.as_slice() {
            ["RUN", contender, mode, n, depth, ..] => runs.push(Run {
                contender: contender.to_string(),
                mode: mode.to_string(),
                n: n.parse().unwrap(),
                depth: depth.parse().unwrap(),
                ..Run::default()
            }),
            ["RESULT", _, key, p50, ..] => {
                let value = p50.trim_start_matches("p50_us=").parse().unwrap();
                runs.last_mut().unwrap().values.insert(key.to_string(), value);
            }
            ["SCALAR", _, key, value] => {
                runs.last_mut().unwrap().values.insert(key.to_string(), value.parse().unwrap());
            }
            ["CHECK", _, key, value] => {
                runs.last_mut().unwrap().checks.insert(key.to_string(), value.to_string());
            }
            _ => {}
        }
    }
    runs
}

struct Row {
    label: String,
    keys: Vec<String>,
    mode: &'static str,
    n: Option<u64>,
    depth: u32,
    needs: &'static [&'static str],
}

fn rows(runs: &[Run]) -> Vec<Row> {
    let main = |label: &str, keys: &[&str], needs: &'static [&'static str]| Row {
        label: label.into(),
        keys: keys.iter().map(|k| k.to_string()).collect(),
        mode: "main",
        n: None,
        depth: 1,
        needs,
    };
    let mut rows = vec![
        main("a. Velocity system, columns, no marks", &["a_velocity_10k_of_1M"], &["positions"]),
        main("b. Full pass, columns, no marks", &["b_full_pass_1M"], &["bounds"]),
        main("a. Velocity system, the library's query", &["api_a_velocity_query"], &["positions"]),
        main("b. Full pass, the library's query", &["api_b_full_pass_query"], &["bounds"]),
        main("c. Query of three", &["c_query_T_V_M"], &["positions"]),
        main("d. Attach and detach 10k", &["d_attach_detach_10k"], &["highlights"]),
        main("d. Attach one", &["d_single_attach"], &["highlights"]),
        main("e. Create and destroy 10k", &["e_create_destroy_10k"], &["snapshot", "children"]),
        main("f. Children of one parent", &["f_children_per_parent"], &["children"]),
        main("f. New parent for 10k", &["f_reparent_10k"], &["children"]),
        main("g. 100k reads by id", &["g_random_read_100k"], &["reads"]),
        main("h. Move 10k, feed the grid; the library's change tracking", &["h_move_feed_10k"], &["grid"]),
        main("h. Move 10k, feed the grid; an added list", &["h_move_feed_10k_added_list", "h_move_feed_10k"], &["grid"]),
        main("h. Read what the view covers", &["h_viewport_read"], &["reads"]),
        main("i. Write 10k, collect changes; the library's tracking", &["i_delta_10k_to_bytes"], &["delta"]),
        main("i. Write 10k, collect changes; an added list", &["i_delta_10k_to_bytes_added_list", "i_delta_10k_to_bytes"], &["delta"]),
        main("i. Snapshot of all", &["i_snapshot_1M_to_bytes"], &["snapshot"]),
        main("j. Iterate 10k of a type made at run time", &["j_runtime_iter_10k"], &["runtime_spins"]),
        main("j. Iterate 10k of a compiled type", &["j_compiletime_iter_10k"], &["compiled_spins"]),
        main("k. 10k events", &["k_events_10k"], &["velocities"]),
        main("Memory, bytes per entity", &["o_bytes_per_element"], &["snapshot"]),
        main("Load the board, ms", &["e2_bulk_load_ms"], &["snapshot", "children"]),
        main("Grid alone, move 10k (harness, not store)", &["h_ref_grid_move_only_10k"], &[]),
    ];
    let mut boards: Vec<_> = runs.iter().map(Run::board).filter(|b| b.0 != "main").collect();
    boards.sort_unstable();
    boards.dedup();
    for (mode, n, depth) in boards {
        if mode == "tree" {
            rows.push(Row {
                label: format!("Whole tree, {depth} deep, {n} nodes"),
                keys: vec![format!("f_propagate_depth_{depth}")],
                mode: "tree",
                n: Some(n),
                depth,
                needs: &["tree"],
            });
        } else {
            let scale: [(&str, String, &'static [&'static str]); 3] = [
                ("Velocity system", format!("n_a_velocity_n{n}"), &["positions"]),
                ("Full pass", format!("n_b_full_pass_n{n}"), &["bounds"]),
                ("Bytes per entity", "n_bytes_per_element".into(), &["positions"]),
            ];
            for (label, key, needs) in scale {
                rows.push(Row { label: format!("Scale {n}: {label}"), keys: vec![key], mode: "scale", n: Some(n), depth, needs });
            }
        }
    }
    rows
}

enum Cell {
    Missing,
    Differs,
    Best(f64, String),
}

/// One round's value for a row: none when the round is on another board or lacks it, an error when its checks aren't our store's.
fn value(runs: &[Run], run: &Run, row: &Row) -> Option<Result<f64, ()>> {
    let same_board = |r: &Run| r.mode == row.mode && r.depth == row.depth && row.n.is_none_or(|n| n == r.n);
    if !same_board(run) {
        return None;
    }
    let ours = runs.iter().find(|r| r.contender == "store" && same_board(r));
    let value = *row.keys.iter().find_map(|k| run.values.get(k))?;
    let equal = row.needs.iter().all(|k| run.checks.contains_key(*k) && run.checks.get(*k) == ours.and_then(|o| o.checks.get(*k)));
    Some(if equal { Ok(value) } else { Err(()) })
}

/// The best of one contender over its rounds; `Differs` when no run has our store's checks.
fn best(runs: &[Run], row: &Row, contender: impl Fn(&str) -> bool) -> Cell {
    let mut cell = Cell::Missing;
    for run in runs.iter().filter(|r| contender(&r.contender)) {
        cell = match (value(runs, run, row), cell) {
            (Some(Err(())), Cell::Missing) => Cell::Differs,
            (None | Some(Err(())), cell) => cell,
            (Some(Ok(v)), Cell::Best(least, by)) if least <= v => Cell::Best(least, by),
            (Some(Ok(v)), _) => Cell::Best(v, run.contender.clone()),
        };
    }
    cell
}

/// The call `core/src/lib` really makes for a row, by the element's id or by a handle; none for rows that don't count.
fn real_call(label: &str) -> Option<&'static str> {
    const SKIPPED: [&str; 3] = ["Grid alone", "h. Move 10k, feed the grid; the library's", "i. Write 10k, collect changes; the library's"];
    const BY_HANDLE: [&str; 3] = ["f. Children", "h. Read what the view covers", "Whole tree"];
    let starts = |list: &[&str]| list.iter().any(|l| label.starts_with(l));
    if starts(&SKIPPED) {
        return None;
    }
    Some(if starts(&BY_HANDLE) { "store/handles" } else { "store" })
}

/// The best round of a contender, and how much more its second best took: the noise of the run.
fn best_and_noise(runs: &[Run], row: &Row, contender: &str) -> Option<(f64, f64)> {
    let of = runs.iter().filter(|r| r.contender == contender);
    let mut rounds: Vec<f64> = of.filter_map(|run| value(runs, run, row)?.ok()).collect();
    rounds.sort_by(f64::total_cmp);
    let least = *rounds.first()?;
    Some((least, rounds.get(1).map_or(0.0, |second| second / least - 1.0)))
}

fn print_verdicts(runs: &[Run], contenders: &[&str]) {
    println!("\n## Our store by the call DaVinci really makes, against the fastest Rust\n");
    println!("A tie is a difference no larger than that between the two best rounds of either.\n");
    println!("| Workload | Ours | Fastest Rust | Which | Rust / ours | Noise | |\n|---|---|---|---|---|---|---|");
    let (mut wins, mut ties, mut losses) = (0, 0, 0);
    for row in rows(runs) {
        let Some((ours, our_noise)) = real_call(&row.label).and_then(|call| best_and_noise(runs, &row, call)) else { continue };
        let rust = contenders
            .iter()
            .filter(|c| !c.contains('+') && ["bevy", "hecs", "shipyard"].iter().any(|name| c.starts_with(name)))
            .filter_map(|c| best_and_noise(runs, &row, c).map(|(v, noise)| (v, noise, *c)))
            .min_by(|a, b| a.0.total_cmp(&b.0));
        let Some((theirs, their_noise, by)) = rust else { continue };
        let (ratio, noise) = (theirs / ours, our_noise.max(their_noise));
        let verdict = if (ratio - 1.0).abs() <= noise {
            ties += 1;
            "tie"
        } else if ratio > 1.0 {
            wins += 1;
            "win"
        } else {
            losses += 1;
            "LOSS"
        };
        println!("| {} | {} | {} | {by} | {ratio:.2} | {:.0}% | {verdict} |", row.label, number(ours), number(theirs), noise * 100.0);
    }
    println!("\n{wins} wins, {ties} ties, {losses} losses");
}

fn number(v: f64) -> String {
    match v.abs() {
        a if a >= 100.0 => format!("{v:.0}"),
        a if a >= 10.0 => format!("{v:.1}"),
        _ => format!("{v:.2}"),
    }
}

fn main() {
    let log = std::fs::read_to_string(std::env::args().nth(1).expect("the log of run.sh")).unwrap();
    let runs = parse(&log);
    let mut contenders: Vec<&str> = runs.iter().map(|r| r.contender.as_str()).collect();
    contenders.sort_unstable();
    contenders.dedup();

    let columns = ["store", "store/handles", "prototype", "bevy", "bevy/default", "hecs", "shipyard", "entt", "flecs", "arrays"];
    // A name with a + is a control, such as store+small; it only shows in the last table.
    let in_column = |column: &str, contender: &str| {
        contender == column || (column != "store" && !contender.contains('+') && contender.starts_with(&format!("{column}/")))
    };
    let columns: Vec<&str> = columns.into_iter().filter(|c| contenders.iter().any(|x| in_column(c, x))).collect();

    println!("Best p50 in microseconds, unless the row says otherwise. A library with several ways of doing things shows the best of them;");
    println!("bevy/default is one way for every row: entity by entity, with nothing but what Bevy brings.\n");
    println!("| Workload | {} | Fastest Rust | / store | / store/handles |", columns.join(" | "));
    println!("|---|{}---|---|---|", "---|".repeat(columns.len()));
    for row in rows(&runs) {
        let mut line = format!("| {} |", row.label);
        let (mut store, mut handles) = (None, None);
        let mut rust: Option<(f64, String)> = None;
        for column in &columns {
            let text = match best(&runs, &row, |c| in_column(column, c)) {
                Cell::Missing => "-".into(),
                Cell::Differs => "doesn't count".into(),
                Cell::Best(v, by) => {
                    match *column {
                        "store" => store = Some(v),
                        "store/handles" => handles = Some(v),
                        _ => {}
                    }
                    if ["bevy", "hecs", "shipyard"].contains(column) && rust.as_ref().is_none_or(|(least, _)| v < *least) {
                        rust = Some((v, by.clone()));
                    }
                    let way = by.split_once('/').filter(|_| by != *column).map_or(String::new(), |(_, w)| format!(" ({w})"));
                    number(v) + &way
                }
            };
            line += &format!(" {text} |");
        }
        let ratio = |ours: Option<f64>| match (&rust, ours) {
            (Some((v, _)), Some(ours)) if ours > 0.0 => format!("{:.2}", v / ours),
            _ => "-".into(),
        };
        let fastest = rust.as_ref().map_or("-", |(_, by)| by);
        println!("{line} {fastest} | {} | {} |", ratio(store), ratio(handles));
    }

    print_verdicts(&runs, &contenders);
    println!("\nEnTT, flecs and the arrays tell the grid of each move themselves; the others go through a list of changes.");
    println!("\n## Checks against our store\n");
    println!("| Contender | Board | Equal | Different |\n|---|---|---|---|");
    let mut seen = Vec::new();
    for run in runs.iter().filter(|r| r.contender != "store") {
        let Some(ours) = runs.iter().find(|r| r.contender == "store" && r.board() == run.board()) else { continue };
        let different: Vec<&str> = run.checks.iter().filter(|(k, v)| ours.checks.get(*k) != Some(v)).map(|(k, _)| k.as_str()).collect();
        let line = format!(
            "| {} | {} {} depth {} | {} | {} |",
            run.contender,
            run.mode,
            run.n,
            run.depth,
            run.checks.len() - different.len(),
            if different.is_empty() { "none".into() } else { different.join(", ") }
        );
        if !seen.contains(&line) {
            println!("{line}");
            seen.push(line);
        }
    }

    println!("\n## Trees: nodes equal to a multiply and add rounded once (fused), and rounded twice\n");
    println!("| Contender | Board | Once | Twice |\n|---|---|---|---|");
    let mut seen = Vec::new();
    for run in runs.iter().filter(|r| r.mode == "tree") {
        let count = |key: &str| run.values.get(key).copied().unwrap_or(0.0);
        let (once, twice) = (count("tree_nodes_as_if_rounded_once"), count("tree_nodes_as_if_rounded_twice"));
        let line = format!("| {} | {} nodes, {} deep | {once} | {twice} |", run.contender, count("tree_nodes"), run.depth);
        if !seen.contains(&line) {
            println!("{line}");
            seen.push(line);
        }
    }

    println!("\n## Where our store's time goes\n\nSteps beginning with + include the ones above them.\n");
    println!("| What | Entities | Step | us |\n|---|---|---|---|");
    for part in parts(&log) {
        println!("| {} | {} | {} | {} |", part.what, part.n, part.step, number(part.us));
    }

    println!("\n## Every contender and variant\n");
    println!("| Workload | {} |\n|---|{}", contenders.join(" | "), "---|".repeat(contenders.len()));
    for row in rows(&runs) {
        let cells = contenders.iter().map(|&c| match best(&runs, &row, |x| x == c) {
            Cell::Missing => "-".into(),
            Cell::Differs => "doesn't count".into(),
            Cell::Best(v, _) => number(v),
        });
        println!("| {} | {} |", row.label, cells.collect::<Vec<String>>().join(" | "));
    }
}
