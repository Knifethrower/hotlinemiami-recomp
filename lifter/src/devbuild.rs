//! `build`: the on-device job. Check the player's binary, lift it to LLVM IR, compile that with the kit's clang
//! (parallel jobs sized from free RAM, resumable), and link against the kit's runtime library.
//!
//!   hmlift build <kit> <Hotline> <workdir> <output binary>
//!
//! Kit layout: tc/bin/clang (+ lld, static), sysroot/, lib/libhmrt.so.
//! Progress lines on stdout start with "hmlift:" (for the setup screen).
//! Heat: jobs are limited and paused near the device's critical temperature (thermal.rs). Power-off safety: every
//! finished file is on disk before it counts as done, and resume recompiles any object that is not a whole ELF file.

use sha2::{Digest, Sha256};
use crate::thermal::{sync_all_fs, Heat, Level};
use std::io::Write;
use std::os::unix::process::CommandExt;
use std::path::{Path, PathBuf};
use std::process::{Child, Command, Stdio};
use std::time::Instant;

/// sha256 of the Linux builds this lifter and runtime are made for.
pub const SUPPORTED: [(&str, &str); 2] = [
    ("e20f21bfac04ed3fc2c1a2edfb3b2b729141efa7667d1dcaafc557676280e52b", "GOG"),
    ("6f04412d013dbffea0aaf3fbe8501799020a4da259a5817c276502fc2dca47e2", "Steam"),
];
const RESERVE_MB: u64 = 80; // left for the rest of the system while compiling
/// clang's code pages, shared by all jobs (static clang: ~40 MB resident per job, counted once).
const CLANG_TEXT_MB: u64 = 60;
/// Predicted peak private (anonymous) memory of one clang job for `ir` bytes of IR text on stdin. Fit on the TrimUI
/// Smart Pro (own clang 18.1.8): RssAnon = 8 MB + 15.5 MB per MB of IR (file input, 7 files: 1.1-7.2 MB IR,
/// 23-122 MB); stdin adds the text buffer itself (+1 MB/MB) and the rest is margin.
fn predict_mb(ir: u64) -> u64 { 16 + ir * 18 / (1 << 20) }

/// Uncompressed IR size (gzip trailer): ordering and the memory model.
fn src_size(p: &Path) -> u64 {
    let n = p.metadata().map(|m| m.len()).unwrap_or(0);
    use std::io::{Read, Seek, SeekFrom};
    std::fs::File::open(p).ok().and_then(|mut f| {
        f.seek(SeekFrom::End(-4)).ok()?;
        let mut b = [0u8; 4];
        f.read_exact(&mut b).ok()?;
        Some(u32::from_le_bytes(b) as u64)
    }).unwrap_or(n * 4)
}

fn is_ir(p: &Path) -> bool { p.to_string_lossy().ends_with(".ll.gz") }
const LIFTER_STAMP: &str = concat!("hmlift ", env!("CARGO_PKG_VERSION"));

fn say(msg: &str) {
    println!("hmlift: {}", msg);
    let _ = std::io::stdout().flush();
}

fn die(msg: &str) -> ! {
    eprintln!("hmlift: error: {}", msg);
    std::process::exit(1)
}

fn mem_available_mb() -> u64 {
    std::fs::read_to_string("/proc/meminfo").ok()
        .and_then(|s| s.lines().find(|l| l.starts_with("MemAvailable:"))
            .and_then(|l| l.split_whitespace().nth(1)).and_then(|v| v.parse::<u64>().ok()))
        .map(|kb| kb / 1024).unwrap_or(512)
}

/// A finished object: an ELF file (not empty, not cut off at the header) newer than its IR.
fn obj_ok(obj: &Path, src: &Path) -> bool {
    use std::io::Read;
    let mut h = [0u8; 4];
    newer(obj, src) && obj.metadata().map(|m| m.len() > 64).unwrap_or(false)
        && std::fs::File::open(obj).and_then(|mut f| f.read_exact(&mut h)).is_ok() && h == *b"\x7fELF"
}

/// Put a file's data on disk, then give it its final name.
fn commit(tmp: &Path, dst: &Path) {
    if let Ok(f) = std::fs::File::open(tmp) { let _ = f.sync_all(); }
    std::fs::rename(tmp, dst).unwrap();
    if let Some(d) = dst.parent() { if let Ok(f) = std::fs::File::open(d) { let _ = f.sync_all(); } }
}

fn newer(a: &Path, b: &Path) -> bool {
    match (a.metadata().and_then(|m| m.modified()), b.metadata().and_then(|m| m.modified())) {
        (Ok(x), Ok(y)) => x >= y,
        _ => false,
    }
}

pub fn run(args: &[String]) {
    if args.len() < 4 {
        die("usage: hmlift build <kit> <Hotline> <workdir> <output>");
    }
    let kit = PathBuf::from(&args[0]);
    let game = PathBuf::from(&args[1]);
    let work = PathBuf::from(&args[2]);
    let out = PathBuf::from(&args[3]);
    let t0 = Instant::now();
    let mut heat = Heat::new();

    // 1. the player's binary must be the build we support
    let bytes = std::fs::read(&game).unwrap_or_else(|e| die(&format!("cannot read {}: {}", game.display(), e)));
    let hash = format!("{:x}", Sha256::digest(&bytes));
    let build = SUPPORTED.iter().find(|(h, _)| *h == hash).map(|(_, n)| *n);
    if build.is_none() && std::env::var_os("HMLIFT_ANY_BINARY").is_none() {
        die(&format!("{} is not the GOG or Steam Linux build (sha256 {})", game.display(), hash));
    }
    say(&format!("game binary verified ({} Linux build)", build.unwrap_or("unknown")));

    // 2. lift (skipped when a finished lift from this lifter version is there)
    let gen = work.join("gen");
    let stamp = gen.join(".lifted");
    let want_stamp = format!("{} {}", LIFTER_STAMP, hash);
    if std::fs::read_to_string(&stamp).ok().as_deref() != Some(want_stamp.as_str()) {
        say("lifting");
        let _ = std::fs::remove_dir_all(&gen);
        // a child process: all of the lifter's memory is back before the compile jobs start
        let me = std::env::current_exe().unwrap_or_else(|e| die(&format!("cannot find myself: {}", e)));
        let mut child = Command::new(me).arg("gen").arg(&game).arg(&gen).process_group(0).spawn()
            .unwrap_or_else(|e| die(&format!("cannot start the lifter: {}", e)));
        let pg = child.id() as i32;
        let st = loop {
            if let Some(st) = child.try_wait().unwrap() { break st; }
            heat.apply(&[pg], &say);
            std::thread::sleep(std::time::Duration::from_millis(500));
        };
        if !st.success() { die("lifting failed"); }
        sync_all_fs();   // the IR is on disk before the stamp says the lift is done
        std::fs::write(&stamp, &want_stamp).unwrap();
        sync_all_fs();
    }
    drop(bytes);
    say(&format!("lifted ({:.0} s)", t0.elapsed().as_secs_f32()));
    if std::env::var("HMLIFT_STOP_AFTER").ok().as_deref() == Some("lift") { return; }

    // 3. compile
    let objdir = work.join("obj");
    std::fs::create_dir_all(&objdir).unwrap();
    for e in std::fs::read_dir(&objdir).unwrap().flatten() {   // jobs cut off by a stop or power-off
        if e.path().to_string_lossy().ends_with(".tmp") { let _ = std::fs::remove_file(e.path()); }
    }
    let mut srcs: Vec<(PathBuf, u64)> = std::fs::read_dir(&gen).unwrap().flatten()
        .map(|e| e.path())
        .filter(|p| is_ir(p))
        .map(|p| { let n = src_size(&p); (p, n) })
        .collect();
    srcs.sort_by(|a, b| b.1.cmp(&a.1)); // biggest first
    let total = srcs.len();
    let todo: Vec<(PathBuf, u64)> = srcs.into_iter()
        .filter(|(p, _)| !obj_ok(&objdir.join(obj_name(p)), p)).collect();
    let cpus = std::thread::available_parallelism().map(|n| n.get()).unwrap_or(4) as u64;
    let jobs_env = std::env::var("HMLIFT_JOBS").ok().and_then(|v| v.parse::<u64>().ok());
    let jobs = jobs_env.unwrap_or(cpus) as usize;
    // memory budget: what is free now (lifter gone) minus a reserve; each file reserves its predicted peak
    let avail = std::env::var("HMLIFT_MEM_MB").ok().and_then(|v| v.parse::<u64>().ok()).unwrap_or_else(mem_available_mb);
    let budget = avail.saturating_sub(RESERVE_MB + CLANG_TEXT_MB);
    say(&format!("compiling {} of {} files: up to {} jobs in a {} MB memory budget", todo.len(), total, jobs, budget));
    say(&format!("heat guard: {}", heat.describe()));

    let clang = kit.join("tc/bin/clang");
    let sysroot = kit.join("sysroot");
    let mut running: Vec<(Child, PathBuf, PathBuf, u64, Option<std::thread::JoinHandle<()>>)> = Vec::new();
    let mut queue = todo.into_iter().peekable();
    let mut done = total - queue.len();
    let mut peak_jobs = 0usize;
    let mut last_heat = Instant::now();
    let mut lv = heat.apply(&[], &say);
    loop {
        // near the critical temperature: one job at a time; at it: none (running ones are paused)
        let limit = match lv { Level::Cool => jobs, Level::Warm => 1, Level::Hot => 0 };
        while running.len() < limit {
            let Some((_, size)) = queue.peek() else { break };
            let need = predict_mb(*size);
            let used: u64 = running.iter().map(|r| r.3).sum();
            if !running.is_empty() && used + need > budget { break; }
            let (src, _) = queue.next().unwrap();
            let obj = objdir.join(obj_name(&src));
            let tmp = obj.with_extension("o.tmp");
            let cold = src.file_name().unwrap().to_string_lossy().starts_with("cold_");
            // IR functions carry noinline + the C build's attributes; the text is inflated into clang's stdin
            let mut child = Command::new(&clang)
                .arg(if cold { "-O1" } else { "-O2" })
                .args(["--target=aarch64-linux-gnu", "-c", "-w", "-march=armv8-a", "-x", "ir", "-"])
                .stdin(Stdio::piped())
                .arg("-o").arg(&tmp)
                .process_group(0)
                .spawn().unwrap_or_else(|e| die(&format!("cannot start clang: {}", e)));
            let mut stdin = child.stdin.take().unwrap();
            let src2 = src.clone();
            let feeder = Some(std::thread::spawn(move || {
                let f = std::fs::File::open(&src2).unwrap_or_else(|e| die(&format!("cannot read {}: {}", src2.display(), e)));
                let mut z = flate2::read::GzDecoder::new(std::io::BufReader::new(f));
                let _ = std::io::copy(&mut z, &mut stdin);   // clang exiting early is reported by its status
            }));
            running.push((child, tmp, obj, need, feeder));
            peak_jobs = peak_jobs.max(running.len());
        }
        if running.is_empty() && queue.peek().is_none() { break; }
        // wait for any job, watching the heat (a paused build waits here until the device cools down)
        let mut finished = None;
        while finished.is_none() {
            for (k, (c, _, _, _, _)) in running.iter_mut().enumerate() {
                if let Some(st) = c.try_wait().unwrap() { finished = Some((k, st)); break; }
            }
            if finished.is_some() { break; }
            std::thread::sleep(std::time::Duration::from_millis(200));
            if last_heat.elapsed().as_millis() >= 1000 {
                last_heat = Instant::now();
                let pgs: Vec<i32> = running.iter().map(|r| r.0.id() as i32).collect();
                let was = lv;
                lv = heat.apply(&pgs, &say);
                if running.is_empty() && lv != Level::Hot { break; }   // cooled down with nothing running
                if was == Level::Hot && lv != Level::Hot && running.len() < jobs { break; }
            }
        }
        let Some((k, st)) = finished else { continue };
        let (_, tmp, obj, _, feeder) = running.remove(k);
        if let Some(t) = feeder { let _ = t.join(); }
        if !st.success() {
            for (mut c, _, _, _, _) in running { let _ = c.kill(); }
            die(&format!("compile failed: {}", obj.display()));
        }
        commit(&tmp, &obj); // only complete objects, on disk, count on resume
        done += 1;
        say(&format!("compiled {}/{}", done, total));
        let _ = std::fs::write(work.join("progress.json"),
            format!("{{\"stage\":\"compile\",\"done\":{},\"total\":{}}}\n", done, total));
    }

    say(&format!("compiled with up to {} jobs at once", peak_jobs));

    // 4. link
    say("linking");
    let mut objs: Vec<PathBuf> = std::fs::read_dir(&objdir).unwrap().flatten().map(|e| e.path())
        .filter(|p| p.extension().map(|x| x == "o").unwrap_or(false)).collect();
    objs.sort();
    let lib = kit.join("lib");
    let tmp_out = out.with_extension("tmp");
    let st = Command::new(&clang)
        .args(["--target=aarch64-linux-gnu", "-fuse-ld=lld", "-pie", "-rdynamic"])
        .arg(format!("--sysroot={}", sysroot.display()))
        .args(&objs)
        .arg("-L").arg(&lib).arg("-lhmrt")
        .arg("-Wl,-rpath,$ORIGIN").arg("-Wl,--allow-shlib-undefined")
        .args(["-lm", "-lpthread", "-ldl"])
        .arg("-o").arg(&tmp_out)
        .status().unwrap_or_else(|e| die(&format!("cannot start the linker: {}", e)));
    if !st.success() { die("link failed"); }
    commit(&tmp_out, &out);
    let _ = std::fs::write(work.join("progress.json"), "{\"stage\":\"done\"}\n");
    say(&format!("done in {:.0} s: {}", t0.elapsed().as_secs_f32(), out.display()));
}

fn obj_name(src: &Path) -> String {
    format!("{}.o", src.file_stem().unwrap().to_string_lossy())
}
