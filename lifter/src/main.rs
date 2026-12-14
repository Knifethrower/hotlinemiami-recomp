mod devbuild;
mod gen;
mod image;
mod ir;
mod lift;
mod survey;
mod thermal;

use std::env;

fn usage() -> ! {
    eprintln!("usage: hmlift survey|gen <Hotline> [outdir]\n       hmlift build <kit> <Hotline> <workdir> <output>");
    std::process::exit(2)
}

fn main() {
    let args: Vec<String> = env::args().collect();
    if args.len() < 3 {
        usage();
    }
    if args[1] == "build" {
        devbuild::run(&args[2..]);
        return;
    }
    let bytes = std::fs::read(&args[2]).expect("read input");
    let img = image::Image::load(&bytes);
    let out = args.get(3).map(|s| s.as_str());
    match args[1].as_str() {
        "survey" => survey::run(&img, out.unwrap_or("survey-out")),
        "gen" => gen::run(&img, out.unwrap_or("gen")),
        _ => usage(),
    }
}
