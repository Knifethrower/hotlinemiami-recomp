//! i386 -> LLVM IR (text) emitter. Same calling convention, runtime and analysis as the C emitter in lift.rs:
//!   i64 @F_xxxxxxxx(i32 esp, i32 eax, i32 ecx, i32 edx)
//! Registers, flags, x87 slots and xmm low lanes are allocas (SROA/mem2reg turn them into SSA values); guest memory is
//! `inttoptr i32` + align-1 loads/stores, exactly what clang makes of hm.h's L32() etc. The IR goes straight into
//! `clang -x ir`, so the C frontend (parse, Sema, IRGen: ~26 % of the compile) is skipped.

use crate::lift::{flag_dead_defs, private_slots, FuncCode, Program, FK, SRET_IMPORTS};
use iced_x86::{ConditionCode, FlowControl, Instruction, Mnemonic, OpKind, Register};
use std::collections::{BTreeMap, BTreeSet, HashMap};
use std::fmt::Write as _;

/// Module prelude: runtime functions, thread-locals and intrinsics every chunk may use.
pub const PRELUDE: &str = "\
@hm_retimm = external thread_local global i32, align 4
@hm_fret = external thread_local global double, align 8
@hm_fpcw = external thread_local global i32, align 4
@hm_fsw = external thread_local global i32, align 4
declare ptr @hm_icall(i32)
declare i32 @hm_cond_rt(i32, i32, i32, i32, i32, i32, double, double)
declare i32 @hm_fist16(double)
declare i32 @hm_fist32(double)
declare i64 @hm_fist64(double)
declare i32 @hm_cvtt32(double)
declare double @hm_frndint(double)
declare double @remainder(double, double)
declare void @hm_cpuid(ptr, ptr, ptr, ptr)
declare void @hm_unimpl() noreturn
declare void @hm_unimpl_at(i32) noreturn
declare void @hm_bad_jump(i32, i32) noreturn
declare void @hm_fell_off(i32) noreturn
declare void @hm_unknown_call(i32) noreturn
declare void @hm_trace_fn(i32, i32)
declare ptr @llvm.threadlocal.address.p0(ptr)
declare i32 @llvm.ctpop.i32(i32)
declare i32 @llvm.ctlz.i32(i32, i1)
declare double @llvm.fabs.f64(double)
declare double @llvm.sqrt.f64(double)
";

/// Module epilogue: function attributes as clang gives the C chunks, and PIE module flags (initial-exec TLS).
pub const EPILOGUE: &str = "\
attributes #0 = { noinline nounwind \"frame-pointer\"=\"non-leaf\" \"no-builtins\" \"no-trapping-math\"=\"true\" }
!llvm.module.flags = !{!0, !1}
!0 = !{i32 8, !\"PIC Level\", i32 2}
!1 = !{i32 7, !\"PIE Level\", i32 2}
";

const GPRS: [&str; 8] = ["eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi"];

fn reg32(r: Register) -> &'static str {
    GPRS[r.full_register32().number()]
}

fn c32(v: u32) -> String { (v as i32).to_string() }

fn fk_val(k: FK, bits: u32) -> u32 {
    let kind = match k { FK::Sub => 0x100, FK::Add => 0x200, FK::Logic => 0x300, FK::Sbb => 0x400, FK::Adc => 0x500,
        FK::Fcmp => 0x600, FK::Sahf => 0x700, FK::Bt => 0x800, FK::Mulov => 0x900 };
    kind | bits
}

pub struct IrEmitter<'p, 'a> {
    p: &'p Program<'a>,
    out: String,
    t: u32,
    open: bool,
    flag: Option<(FK, u32)>,
    depth: i32,
    dead: bool,                       // flag defs of the current instruction are never read
    slots: BTreeMap<i32, u32>,        // promoted frame slots: ebp offset -> size
    fregs: BTreeSet<String>,          // x87/xmm/scratch allocas used (besides GPRs and flag vars)
    unimpl: BTreeMap<String, u32>,
    pub calls: BTreeSet<String>,
    pub parts: Vec<String>,           // split_parts: part functions of the last huge function
}

impl<'p, 'a> IrEmitter<'p, 'a> {
    pub fn new(p: &'p Program<'a>) -> Self {
        IrEmitter { p, out: String::new(), t: 0, open: true, flag: None, depth: 0, dead: false, slots: BTreeMap::new(),
            fregs: BTreeSet::new(), unimpl: BTreeMap::new(), calls: BTreeSet::new(), parts: Vec::new() }
    }
    pub fn take(&mut self) -> String { std::mem::take(&mut self.out) }
    pub fn unimpl(&self) -> &BTreeMap<String, u32> { &self.unimpl }

    // --- low level -------------------------------------------------------------------------------

    fn tmp(&mut self) -> String { self.t += 1; format!("%v{}", self.t) }
    fn label(&mut self, p: &str) -> String { self.t += 1; format!("{}{}", p, self.t) }

    fn e(&mut self, s: &str) {
        if !self.open {
            // code after a terminator (only reachable through a later label, or dead): give it a block
            let l = self.label("D");
            let _ = writeln!(self.out, "{}:", l);
            self.open = true;
        }
        self.out.push_str("  ");
        self.out.push_str(s);
        self.out.push('\n');
    }
    fn term(&mut self, s: &str) { self.e(s); self.open = false; }
    fn begin(&mut self, l: &str) {
        if self.open { let s = format!("br label %{}", l); self.e(&s); }
        let _ = writeln!(self.out, "{}:", l);
        self.open = true;
    }
    fn v(&mut self, expr: &str) -> String { let t = self.tmp(); let s = format!("{} = {}", t, expr); self.e(&s); t }
    fn bin(&mut self, op: &str, ty: &str, a: &str, b: &str) -> String { self.v(&format!("{} {} {}, {}", op, ty, a, b)) }
    fn mask(&mut self, bits: u32, v: &str) -> String {
        if bits >= 32 { v.to_string() } else { self.bin("and", "i32", v, &c32((1u32 << bits) - 1)) }
    }
    fn zext(&mut self, from: &str, v: &str, to: &str) -> String { self.v(&format!("zext {} {} to {}", from, v, to)) }
    fn trunc(&mut self, from: &str, v: &str, to: &str) -> String { self.v(&format!("trunc {} {} to {}", from, v, to)) }
    fn ity(bits: u32) -> String { format!("i{}", bits) }

    fn get(&mut self, r: &str) -> String { self.v(&format!("load i32, ptr %{}", r)) }
    fn put(&mut self, r: &str, v: &str) { let s = format!("store i32 {}, ptr %{}", v, r); self.e(&s); }
    fn getd(&mut self, r: &str) -> String { self.fregs.insert(r.to_string()); self.v(&format!("load double, ptr %{}", r)) }
    fn putd(&mut self, r: &str, v: &str) { self.fregs.insert(r.to_string()); let s = format!("store double {}, ptr %{}", v, r); self.e(&s); }
    fn getq(&mut self, r: &str) -> String { self.fregs.insert(r.to_string()); self.v(&format!("load i64, ptr %{}", r)) }
    fn putq(&mut self, r: &str, v: &str) { self.fregs.insert(r.to_string()); let s = format!("store i64 {}, ptr %{}", v, r); self.e(&s); }
    /// Flag-variable store; dropped when the def is dead (same rule as strip_flag_stores in the C emitter).
    fn putf(&mut self, r: &str, v: &str) { if !self.dead { self.put(r, v); } }
    fn putfd(&mut self, r: &str, v: &str) { if !self.dead { self.putd(r, v); } }

    fn tls(&mut self, g: &str) -> String { self.v(&format!("call ptr @llvm.threadlocal.address.p0(ptr @{})", g)) }
    fn tls_get(&mut self, g: &str) -> String { let p = self.tls(g); self.v(&format!("load i32, ptr {}", p)) }
    fn tls_put(&mut self, g: &str, v: &str) { let p = self.tls(g); let s = format!("store i32 {}, ptr {}", v, p); self.e(&s); }

    /// Effective address of the memory operand as an i32 value.
    fn ea(&mut self, i: &Instruction) -> String {
        let mut acc: Option<String> = None;
        if i.memory_base() != Register::None { acc = Some(self.get(reg32(i.memory_base()))); }
        if i.memory_index() != Register::None {
            let x = self.get(reg32(i.memory_index()));
            let s = i.memory_index_scale();
            let x = if s == 1 { x } else { self.bin("shl", "i32", &x, &(s.trailing_zeros()).to_string()) };
            acc = Some(match acc { Some(a) => self.bin("add", "i32", &a, &x), None => x });
        }
        let d = i.memory_displacement32();
        match acc {
            None => c32(d),
            Some(a) if d == 0 => a,
            Some(a) => self.bin("add", "i32", &a, &c32(d)),
        }
    }
    /// Pointer for the memory operand: a promoted frame slot, else the guest address.
    fn mp(&mut self, i: &Instruction) -> String {
        if i.memory_base() == Register::EBP && i.memory_index() == Register::None {
            let off = i.memory_displacement32() as i32;
            if let Some(&sz) = self.slots.get(&off) {
                if sz == i.memory_size().size() as u32 { return Self::slot_name(off); }
            }
        }
        let a = self.ea(i);
        self.v(&format!("inttoptr i32 {} to ptr", a))
    }
    fn slot_name(off: i32) -> String { if off < 0 { format!("%S_m{:x}", -off) } else { format!("%S_p{:x}", off) } }
    fn ld(&mut self, ty: &str, p: &str) -> String { self.v(&format!("load {}, ptr {}, align 1", ty, p)) }
    fn stm(&mut self, ty: &str, v: &str, p: &str) { let s = format!("store {} {}, ptr {}, align 1", ty, v, p); self.e(&s); }

    fn opbits(i: &Instruction, n: u32) -> u32 {
        match i.op_kind(n) {
            OpKind::Register => {
                let r = i.op_register(n);
                if r.is_gpr8() { 8 } else if r.is_gpr16() { 16 } else { 32 }
            }
            OpKind::Memory => (i.memory_size().size() * 8) as u32,
            OpKind::Immediate8 => 8,
            OpKind::Immediate16 | OpKind::Immediate8to16 => 16,
            _ => 32,
        }
    }

    /// Operand n as a zero-extended i32 value.
    fn rd(&mut self, i: &Instruction, n: u32) -> String {
        match i.op_kind(n) {
            OpKind::Register => {
                let r = i.op_register(n);
                let f = reg32(r);
                let v = self.get(f);
                if r.is_gpr32() { v }
                else if r.is_gpr16() { self.mask(16, &v) }
                else if matches!(r, Register::AH | Register::CH | Register::DH | Register::BH) {
                    let s = self.bin("lshr", "i32", &v, "8");
                    self.mask(8, &s)
                } else { self.mask(8, &v) }
            }
            OpKind::Memory => {
                let b = (i.memory_size().size() * 8) as u32;
                let p = self.mp(i);
                let t = Self::ity(b);
                let x = self.ld(&t, &p);
                if b < 32 { self.zext(&t, &x, "i32") } else if b > 32 { self.trunc(&t, &x, "i32") } else { x }
            }
            OpKind::Immediate8 => c32(i.immediate(n) as u8 as u32),
            OpKind::Immediate16 | OpKind::Immediate8to16 => c32(i.immediate(n) as u16 as u32),
            _ => c32(i.immediate(n) as u32),
        }
    }

    /// Write an i32 value to operand n (narrow destinations take the low bits).
    fn wr(&mut self, i: &Instruction, n: u32, v: &str) {
        match i.op_kind(n) {
            OpKind::Register => {
                let r = i.op_register(n);
                let f = reg32(r);
                if r.is_gpr32() { self.put(f, v); return; }
                let old = self.get(f);
                let (keep, sh, m) = if r.is_gpr16() { (0xffff0000u32, 0, 0xffffu32) }
                    else if matches!(r, Register::AH | Register::CH | Register::DH | Register::BH) { (0xffff00ff, 8, 0xff) }
                    else { (0xffffff00, 0, 0xff) };
                let k = self.bin("and", "i32", &old, &c32(keep));
                let mut x = self.bin("and", "i32", v, &c32(m));
                if sh != 0 { x = self.bin("shl", "i32", &x, &sh.to_string()); }
                let r2 = self.bin("or", "i32", &k, &x);
                self.put(f, &r2);
            }
            OpKind::Memory => {
                let b = (i.memory_size().size() * 8) as u32;
                let p = self.mp(i);
                let t = Self::ity(b);
                let x = if b < 32 { self.trunc("i32", v, &t) } else if b > 32 { self.zext("i32", v, &t) } else { v.to_string() };
                self.stm(&t, &x, &p);
            }
            _ => { self.e("call void @hm_unimpl()"); self.term("unreachable"); }
        }
    }

    fn setflags(&mut self, k: FK, bits: u32, a: &str, b: &str, r: &str) {
        self.putf("fk", &c32(fk_val(k, bits)));
        self.putf("fa", a);
        self.putf("fb", b);
        self.putf("fr", r);
        self.flag = Some((k, bits));
    }

    fn not1(&mut self, c: &str) -> String { self.bin("xor", "i1", c, "true") }
    fn icmp(&mut self, pred: &str, ty: &str, a: &str, b: &str) -> String { self.v(&format!("icmp {} {} {}, {}", pred, ty, a, b)) }
    fn fcmp(&mut self, pred: &str, a: &str, b: &str) -> String { self.v(&format!("fcmp {} double {}, {}", pred, a, b)) }

    /// i1 value of an x86 condition code from the lazy flag state (static def if known).
    fn cond(&mut self, cc: ConditionCode) -> String {
        use ConditionCode as C;
        let generic = |s: &mut Self| -> String {
            let (fk, fa, fb, fr, fc) = (s.get("fk"), s.get("fa"), s.get("fb"), s.get("fr"), s.get("fc"));
            let (da, db) = (s.getd("fda"), s.getd("fdb"));
            let r = s.v(&format!("call i32 @hm_cond_rt(i32 {}, i32 {}, i32 {}, i32 {}, i32 {}, i32 {}, double {}, double {})",
                fk, cc as u32, fa, fb, fr, fc, da, db));
            s.icmp("ne", "i32", &r, "0")
        };
        let Some((k, bits)) = self.flag else { return generic(self); };
        let ty = Self::ity(bits);
        let narrow = |s: &mut Self, v: String| -> String { if bits < 32 { s.trunc("i32", &v, &ty) } else { v } };
        let sf = |s: &mut Self| -> String { let r = s.get("fr"); let r = narrow(s, r); s.icmp("slt", &ty, &r, "0") };
        let zf = |s: &mut Self| -> String { let r = s.get("fr"); let r = narrow(s, r); s.icmp("eq", &ty, &r, "0") };
        let pf = |s: &mut Self| -> String {
            let r = s.get("fr");
            let b = s.bin("and", "i32", &r, "255");
            let c = s.v(&format!("call i32 @llvm.ctpop.i32(i32 {})", b));
            let o = s.bin("and", "i32", &c, "1");
            s.icmp("eq", "i32", &o, "0")
        };
        match k {
            FK::Sub => {
                let pred = match cc {
                    C::e => Some("eq"), C::ne => Some("ne"), C::b => Some("ult"), C::ae => Some("uge"),
                    C::be => Some("ule"), C::a => Some("ugt"), C::l => Some("slt"), C::ge => Some("sge"),
                    C::le => Some("sle"), C::g => Some("sgt"), _ => None,
                };
                if let Some(pr) = pred {
                    let a = self.get("fa"); let a = narrow(self, a);
                    let b = self.get("fb"); let b = narrow(self, b);
                    return self.icmp(pr, &ty, &a, &b);
                }
                match cc {
                    C::s => sf(self),
                    C::ns => { let x = sf(self); self.not1(&x) }
                    C::p => pf(self),
                    C::np => { let x = pf(self); self.not1(&x) }
                    C::o | C::no => {
                        let (a, b, r) = (self.get("fa"), self.get("fb"), self.get("fr"));
                        let x1 = self.bin("xor", "i32", &a, &b);
                        let x2 = self.bin("xor", "i32", &a, &r);
                        let x3 = self.bin("and", "i32", &x1, &x2);
                        let x4 = self.bin("lshr", "i32", &x3, &(bits - 1).to_string());
                        let x5 = self.bin("and", "i32", &x4, "1");
                        self.icmp(if cc == C::o { "ne" } else { "eq" }, "i32", &x5, "0")
                    }
                    _ => "false".into(),
                }
            }
            FK::Logic => match cc {
                C::e | C::be => zf(self),
                C::ne | C::a => { let x = zf(self); self.not1(&x) }
                C::b | C::o => "false".into(),
                C::ae | C::no => "true".into(),
                C::s | C::l => sf(self),
                C::ns | C::ge => { let x = sf(self); self.not1(&x) }
                C::le => { let z = zf(self); let s = sf(self); self.bin("or", "i1", &z, &s) }
                C::g => { let z = zf(self); let s = sf(self); let o = self.bin("or", "i1", &z, &s); self.not1(&o) }
                C::p => pf(self),
                C::np => { let x = pf(self); self.not1(&x) }
                _ => "false".into(),
            },
            FK::Fcmp => {
                let pred = match cc {
                    C::a => "ogt", C::ae => "oge", C::b => "ult", C::be => "ule",
                    C::e => "ueq", C::ne => "one", C::p => "uno", C::np => "ord",
                    _ => return generic(self),
                };
                let (a, b) = (self.getd("fda"), self.getd("fdb"));
                self.fcmp(pred, &a, &b)
            }
            _ => generic(self),
        }
    }

    fn st(&self, r: Register) -> String { format!("F{}", self.depth - 1 - r.number() as i32) }

    fn fcc(m: Mnemonic) -> ConditionCode {
        use ConditionCode as C;
        match m {
            Mnemonic::Fcmovb => C::b, Mnemonic::Fcmove => C::e, Mnemonic::Fcmovbe => C::be, Mnemonic::Fcmovu => C::p,
            Mnemonic::Fcmovnb => C::ae, Mnemonic::Fcmovne => C::ne, Mnemonic::Fcmovnbe => C::a, _ => C::np,
        }
    }

    fn pc_thunk_reg(&self, t: u32) -> Option<&'static str> {
        let b = self.p.img.bytes_at(t, 4)?;
        if b.len() == 4 && b[0] == 0x8b && b[2] == 0x24 && b[3] == 0xc3 && (b[1] & 0xc7) == 0x04 {
            return Some(GPRS[((b[1] >> 3) & 7) as usize]);
        }
        None
    }

    fn call_target(&mut self, t: u32) -> (String, i32, Option<u32>) {
        if let Some(&k) = self.p.by_addr.get(&t) {
            let fc = &self.p.funcs[k];
            let n = format!("F_{:08x}", t);
            self.calls.insert(n.clone());
            return (n, fc.ret_depth, Some(fc.ret_imm));
        }
        if let Some(n) = self.p.img.imports.get(&t) {
            let n2 = format!("I_{}", n);
            self.calls.insert(n2.clone());
            let imm = if SRET_IMPORTS.contains(&n.as_str()) { 4 } else { 0 };
            return (n2, self.p.float_imports.contains(n) as i32, Some(imm));
        }
        unreachable!()
    }

    /// Call `callee` (a function name or a pointer value) with the guest registers; eax/edx from the result.
    fn do_call(&mut self, callee: &str) {
        let esp = self.get("esp");
        let a = self.bin("add", "i32", &esp, "-4");
        let (x, c, d) = (self.get("eax"), self.get("ecx"), self.get("edx"));
        let r = self.v(&format!("call i64 {}(i32 {}, i32 {}, i32 {}, i32 {})", callee, a, x, c, d));
        let lo = self.trunc("i64", &r, "i32");
        self.put("eax", &lo);
        let h = self.bin("lshr", "i64", &r, "32");
        let hi = self.trunc("i64", &h, "i32");
        self.put("edx", &hi);
    }

    fn after_call(&mut self, rd: i32, imm: Option<u32>) {
        match imm {
            Some(0) => {}
            Some(n) => {
                let e = self.get("esp"); let e2 = self.bin("add", "i32", &e, &c32(n)); self.put("esp", &e2);
                self.tls_put("hm_retimm", "0");
            }
            None => {
                let n = self.tls_get("hm_retimm");
                let e = self.get("esp"); let e2 = self.bin("add", "i32", &e, &n); self.put("esp", &e2);
                self.tls_put("hm_retimm", "0");
            }
        }
        if rd == 1 {
            let p = self.tls("hm_fret");
            let f = self.v(&format!("load double, ptr {}", p));
            let r = format!("F{}", self.depth);
            self.putd(&r, &f);
            self.depth += 1;
        }
        self.flag = None;
    }

    fn unimpl_at(&mut self, i: &Instruction) {
        let key = crate::survey::sig(i);
        *self.unimpl.entry(key).or_insert(0) += 1;
        let s = format!("call void @hm_unimpl_at(i32 {})", c32(i.ip32()));
        self.e(&s);
        self.term("unreachable");
    }

    // --- functions -------------------------------------------------------------------------------

    pub fn emit_func(&mut self, fc: &FuncCode, promote: bool, split: Option<usize>) {
        self.t = 0;
        self.open = true;
        self.flag = None;
        self.depth = 0;
        self.fregs.clear();
        self.slots = if promote && std::env::var_os("HMLIFT_NO_SLOTS").is_none() {
            private_slots(self.p, fc).map(|r| r.0).unwrap_or_default()
        } else { BTreeMap::new() };
        let dead = if std::env::var_os("HMLIFT_NO_FLAGOPT").is_some() { Default::default() } else { flag_dead_defs(fc) };
        let outer = std::mem::take(&mut self.out);
        let mut reachable = true;
        for (k, i) in fc.ins.iter().enumerate() {
            let a = i.ip32();
            if fc.leaders.contains(&a) {
                self.flag = None;
                match fc.depth_in.get(&a) {
                    Some(&d) => { self.depth = d; reachable = true; }
                    None => { reachable = false; }
                }
                if reachable { let l = format!("L_{:08x}", a); self.begin(&l); }
            }
            if !reachable { continue; }
            self.dead = dead.contains(&k);
            self.insn(fc, k, i);
        }
        if self.open {
            let s = format!("call void @hm_fell_off(i32 {})", c32(fc.f.addr));
            self.e(&s);
            self.term("unreachable");
        }
        let body = std::mem::replace(&mut self.out, outer);

        // machine state of this function: (pointer name, IR type, bytes)
        let mut vars: Vec<(String, String, u32)> = Vec::new();
        for r in GPRS.iter().chain(["fk", "fa", "fb", "fr", "fc"].iter()) { vars.push((format!("%{}", r), "i32".into(), 4)); }
        for r in &self.fregs {
            if r.starts_with('X') { vars.push((format!("%{}", r), "i64".into(), 8)); } else { vars.push((format!("%{}", r), "double".into(), 8)); }
        }
        for (&off, &sz) in &self.slots { vars.push((Self::slot_name(off), format!("i{}", sz * 8), sz)); }
        let mut allocas = String::new();
        for (n, t, _) in &vars { let _ = writeln!(allocas, "  {} = alloca {}", n, t); }

        let mut head = String::new();
        for r in ["esp", "eax", "ecx", "edx"] { let _ = writeln!(head, "  store i32 %a.{0}, ptr %{0}", r); }
        for r in ["ebx", "ebp", "esi", "edi", "fk", "fa", "fb", "fr", "fc"] { let _ = writeln!(head, "  store i32 0, ptr %{}", r); }
        for r in &self.fregs {
            let z = if r.starts_with('X') { "i64 0" } else { "double 0.0" };
            let _ = writeln!(head, "  store {}, ptr %{}", z, r);
        }
        // locals start at 0 (as the C emitter's); incoming-argument slots with the caller's value
        // (entry esp = return-address slot)
        let mut n = 0;
        for (&off, &sz) in &self.slots {
            if off < 8 { let _ = writeln!(head, "  store i{} 0, ptr {}", sz * 8, Self::slot_name(off)); continue; }
            n += 1;
            let _ = writeln!(head, "  %e.a{n} = add i32 %a.esp, {}\n  %e.p{n} = inttoptr i32 %e.a{n} to ptr\n  %e.v{n} = load i{b}, ptr %e.p{n}, align 1\n  store i{b} %e.v{n}, ptr {}",
                off - 4, Self::slot_name(off), b = sz * 8);
        }
        if let Some(t) = std::env::var_os("HMLIFT_TRACE") {
            let want = format!("{:x}", fc.f.addr);
            if t.to_string_lossy().split(',').any(|s| s.trim().trim_start_matches("0x").trim_start_matches('0') == want.trim_start_matches('0')) {
                let _ = writeln!(head, "  call void @hm_trace_fn(i32 {}, i32 %a.esp)", c32(fc.f.addr));
            }
        }
        let def = format!("; {}\ndefine i64 @F_{:08x}(i32 %a.esp, i32 %a.eax, i32 %a.ecx, i32 %a.edx) #0 {{\nentry:\n", fc.f.name, fc.f.addr);
        match split {
            None => {
                self.out.push_str(&def);
                self.out.push_str(&allocas);
                self.out.push_str(&head);
                self.out.push_str(&body);
                self.out.push_str("}\n\n");
                self.parts.clear();
            }
            Some(lines) => self.split_parts(fc, &def, &allocas, &head, &body, &vars, lines),
        }
    }

    /// Huge function as a driver plus part functions (each ~`lines` IR lines), cut at leader labels: no SSA value
    /// crosses a leader, so a part only needs the machine state. The driver keeps the state in a buffer; a part
    /// loads it into its own allocas, runs from the label it was entered at, and on a branch into another part
    /// saves the state and returns that label's id (-1 = the function returned; its i64 result is in the buffer).
    /// self.out = the driver; self.parts = the part functions (one file each).
    fn split_parts(&mut self, fc: &FuncCode, def: &str, allocas: &str, head: &str, body: &str, vars: &[(String, String, u32)], lines: usize) {
        let name = format!("F_{:08x}", fc.f.addr);
        // state layout: vars at 8-byte-aligned offsets, then the i64 result
        let mut offs = Vec::new();
        let mut size = 0u32;
        for (_, _, b) in vars { let a = (*b).max(4); size = (size + a - 1) / a * a; offs.push(size); size += b; }
        size = (size + 7) / 8 * 8;
        let ret_off = size;
        size += 8;
        // blocks: (label, lines)
        let is_label = |l: &str| l.ends_with(':') && !l.starts_with(' ') && !l.starts_with(';');
        let mut blocks: Vec<(String, Vec<&str>)> = vec![("S0".into(), Vec::new())];
        for l in body.lines() {
            if is_label(l) { blocks.push((l[..l.len() - 1].to_string(), Vec::new())); } else { blocks.last_mut().unwrap().1.push(l); }
        }
        // parts: new part at an L_ block once the current one holds `lines` lines
        let mut part_of: Vec<usize> = Vec::new();
        let (mut cur, mut n) = (0usize, 0usize);
        for (lab, ls) in &blocks {
            if lab.starts_with("L_") && n >= lines { cur += 1; n = 0; }
            part_of.push(cur);
            n += ls.len() + 1;
        }
        let nparts = cur + 1;
        let block_part: HashMap<&str, usize> = blocks.iter().zip(&part_of).map(|((l, _), &p)| (l.as_str(), p)).collect();
        // entry ids: 0 = function start, then every label entered from another part
        let mut ids: BTreeMap<String, i32> = BTreeMap::new();
        let mut texts: Vec<String> = Vec::new();
        let gep = |o: u32| format!("getelementptr i8, ptr %st, i64 {}", o);
        let re_lab = |l: &str| -> Vec<String> {
            let mut v = Vec::new();
            let mut rest = l;
            while let Some(i) = rest.find("label %") {
                let s = &rest[i + 7..];
                let e = s.find(|c: char| !(c.is_ascii_alphanumeric() || c == '_' || c == '.')).unwrap_or(s.len());
                v.push(s[..e].to_string());
                rest = &s[e..];
            }
            v
        };
        // collect cross-part targets first (ids must be known to every part)
        for (k, (_, ls)) in blocks.iter().enumerate() {
            for l in ls {
                for t in re_lab(l) {
                    let tp = *block_part.get(t.as_str()).unwrap_or_else(|| panic!("{}: unknown label {}", name, t));
                    if tp != part_of[k] {
                        assert!(t.starts_with("L_"), "{}: cross-part branch to non-leader {}", name, t);
                        let id = ids.len() as i32 + 1;
                        ids.entry(t).or_insert(id);
                    }
                }
            }
        }
        for p in 0..nparts {
            let mut t = format!("define hidden i32 @{}_p{}(ptr %st, i32 %go) #0 {{\nentry:\n{}", name, p, allocas);
            for (k, (v, ty, _)) in vars.iter().enumerate() {
                let _ = writeln!(t, "  %ld{k}p = {}\n  %ld{k} = load {ty}, ptr %ld{k}p\n  store {ty} %ld{k}, ptr {v}", gep(offs[k]));
            }
            let mut sw = format!("  switch i32 %go, label %{} [", if p == 0 { "S0" } else { "bad" });
            for (lab, id) in &ids { if block_part[lab.as_str()] == p { let _ = write!(sw, " i32 {}, label %{}", id, lab); } }
            sw.push_str(" ]\n");
            t.push_str(&sw);
            let mut exits: BTreeSet<String> = BTreeSet::new();
            for (k, (lab, ls)) in blocks.iter().enumerate() {
                if part_of[k] != p { continue; }
                let _ = writeln!(t, "{}:", lab);
                for l in ls {
                    let mut l2 = l.to_string();
                    if let Some(v) = l.trim_start().strip_prefix("ret i64 ") {
                        let _ = writeln!(t, "  %rp{k} = {}\n  store i64 {}, ptr %rp{k}\n  ret i32 -1", gep(ret_off), v);
                        continue;
                    }
                    for tl in re_lab(l) {
                        if block_part[tl.as_str()] != p {
                            l2 = l2.replace(&format!("label %{}", tl), &format!("label %x_{}", tl));
                            exits.insert(tl);
                        }
                    }
                    t.push_str(&l2);
                    t.push('\n');
                }
            }
            for x in &exits {
                let _ = writeln!(t, "x_{}:", x);
                for (k, (v, ty, _)) in vars.iter().enumerate() {
                    let _ = writeln!(t, "  %s{k}.{x} = load {ty}, ptr {v}\n  %s{k}p.{x} = {}\n  store {ty} %s{k}.{x}, ptr %s{k}p.{x}", gep(offs[k]));
                }
                let _ = writeln!(t, "  ret i32 {}", ids[x]);
            }
            if p != 0 { t.push_str("bad:\n  unreachable\n"); }
            t.push_str("}\n\n");
            texts.push(t);
        }
        // driver: initial state as the unsplit function, then run parts until one returns
        let mut d = String::from(def);
        d.push_str(allocas);
        d.push_str(head);
        let _ = writeln!(d, "  %st = alloca [{} x i8], align 8", size);
        for (k, (v, ty, _)) in vars.iter().enumerate() {
            let _ = writeln!(d, "  %i{k} = load {ty}, ptr {v}\n  %i{k}p = {}\n  store {ty} %i{k}, ptr %i{k}p", gep(offs[k]));
        }
        d.push_str("  br label %loop\nloop:\n");
        let mut phi = String::from("  %go = phi i32 [ 0, %entry ]");
        for p in 0..nparts { let _ = write!(phi, ", [ %r{p}, %c{p} ]"); }
        d.push_str(&phi); d.push('\n');
        let mut sw = String::from("  switch i32 %go, label %c0 [");
        for (lab, id) in &ids { let _ = write!(sw, " i32 {}, label %c{}", id, block_part[lab.as_str()]); }
        sw.push_str(" ]\n");
        d.push_str(&sw);
        for p in 0..nparts {
            let _ = writeln!(d, "c{p}:\n  %r{p} = call i32 @{name}_p{p}(ptr %st, i32 %go)\n  %e{p} = icmp slt i32 %r{p}, 0\n  br i1 %e{p}, label %done, label %loop");
        }
        let _ = writeln!(d, "done:\n  %rvp = {}\n  %rv = load i64, ptr %rvp\n  ret i64 %rv\n}}\n", gep(ret_off));
        for p in 0..nparts { let _ = writeln!(d, "declare hidden i32 @{}_p{}(ptr, i32)", name, p); }
        self.out.push_str(&d);
        self.parts = texts;
    }

    // --- instructions ----------------------------------------------------------------------------

    fn insn(&mut self, fc: &FuncCode, k: usize, i: &Instruction) {
        use Mnemonic as M;
        let a = i.ip32();
        let m = i.mnemonic();
        let bits = if i.op_count() > 0 { Self::opbits(i, 0) } else { 32 };
        match m {
            M::Nop => {}
            M::Mov | M::Movzx => { let v = self.rd(i, 1); self.wr(i, 0, &v); }
            M::Movsx => {
                let sb = Self::opbits(i, 1);
                let v = self.rd(i, 1);
                let t = self.trunc("i32", &v, &Self::ity(sb));
                let s = self.v(&format!("sext i{} {} to i32", sb, t));
                self.wr(i, 0, &s);
            }
            M::Lea => { let v = self.ea(i); self.wr(i, 0, &v); }
            M::Push => {
                let v = self.rd(i, 0);
                let e = self.get("esp"); let e2 = self.bin("add", "i32", &e, "-4"); self.put("esp", &e2);
                let p = self.v(&format!("inttoptr i32 {} to ptr", e2));
                self.stm("i32", &v, &p);
            }
            M::Pop => {
                let e = self.get("esp");
                let p = self.v(&format!("inttoptr i32 {} to ptr", e));
                let t = self.ld("i32", &p);
                let e2 = self.bin("add", "i32", &e, "4"); self.put("esp", &e2);
                self.wr(i, 0, &t);
            }
            M::Leave => {
                let b = self.get("ebp");
                let p = self.v(&format!("inttoptr i32 {} to ptr", b));
                let t = self.ld("i32", &p);
                self.put("ebp", &t);
                let e2 = self.bin("add", "i32", &b, "4"); self.put("esp", &e2);
            }
            M::Add | M::Sub | M::Cmp | M::And | M::Or | M::Xor | M::Test => {
                if self.dead && matches!(m, M::Cmp | M::Test) { self.flag = None; return; }
                let x = self.rd(i, 0);
                let y = self.rd(i, 1);
                let (op, kind) = match m {
                    M::Add => ("add", FK::Add), M::Sub | M::Cmp => ("sub", FK::Sub),
                    M::And | M::Test => ("and", FK::Logic), M::Or => ("or", FK::Logic), _ => ("xor", FK::Logic),
                };
                let same = i.op0_kind() == OpKind::Register && i.op1_kind() == OpKind::Register && i.op0_register() == i.op1_register();
                let r = if same && matches!(m, M::Xor | M::Sub) { "0".to_string() } else {
                    let r = self.bin(op, "i32", &x, &y);
                    self.mask(bits, &r)
                };
                if !matches!(m, M::Cmp | M::Test) { self.wr(i, 0, &r); }
                self.setflags(kind, bits, &x, &y, &r);
            }
            M::Adc | M::Sbb => {
                let x = self.rd(i, 0);
                let y = self.rd(i, 1);
                let cf = self.cond(ConditionCode::b);
                let c = self.zext("i1", &cf, "i32");
                let (op, kind) = if m == M::Adc { ("add", FK::Adc) } else { ("sub", FK::Sbb) };
                let r1 = self.bin(op, "i32", &x, &y);
                let r2 = self.bin(op, "i32", &r1, &c);
                let r = self.mask(bits, &r2);
                self.wr(i, 0, &r);
                self.setflags(kind, bits, &x, &y, &r);
                self.putf("fc", &c);
            }
            M::Neg => {
                let x = self.rd(i, 0);
                let r = self.bin("sub", "i32", "0", &x);
                let r = self.mask(bits, &r);
                self.wr(i, 0, &r);
                self.setflags(FK::Sub, bits, "0", &x, &r);
            }
            M::Not => { let x = self.rd(i, 0); let v = self.bin("xor", "i32", &x, "-1"); self.wr(i, 0, &v); }
            M::Shl | M::Shr | M::Sar | M::Rol | M::Ror => {
                let x = self.rd(i, 0);
                let c = self.rd(i, 1);
                let n = self.bin("and", "i32", &c, "31");
                let e = match m {
                    M::Shl => self.bin("shl", "i32", &x, &n),
                    M::Shr => self.bin("lshr", "i32", &x, &n),
                    M::Sar => {
                        let s = if bits < 32 {
                            let t = self.trunc("i32", &x, &Self::ity(bits));
                            self.v(&format!("sext i{} {} to i32", bits, t))
                        } else { x.clone() };
                        self.bin("ashr", "i32", &s, &n)
                    }
                    _ => {
                        let bn = self.bin("sub", "i32", &bits.to_string(), &n);
                        let bn = self.bin("and", "i32", &bn, &(bits - 1).to_string());
                        let (p, q) = if m == M::Rol { ("shl", "lshr") } else { ("lshr", "shl") };
                        let u = self.bin(p, "i32", &x, &n);
                        let w = self.bin(q, "i32", &x, &bn);
                        self.bin("or", "i32", &u, &w)
                    }
                };
                if bits != 32 && matches!(m, M::Rol | M::Ror) && i.op1_kind() != OpKind::Immediate8 {
                    *self.unimpl.entry("rot16 by reg".into()).or_insert(0) += 1;
                }
                let r = self.mask(bits, &e);
                self.wr(i, 0, &r);
                if matches!(m, M::Shl | M::Shr | M::Sar) {
                    if i.op1_kind() == OpKind::Immediate8 {
                        self.putf("fk", &c32(fk_val(FK::Logic, bits)));
                        self.putf("fr", &r);
                        self.flag = Some((FK::Logic, bits));
                    } else {
                        if !self.dead { self.cond_flag_store(&n, fk_val(FK::Logic, 32), &r); }
                        self.flag = None;
                    }
                }
            }
            M::Shld | M::Shrd => {
                let x = self.rd(i, 0);
                let y = self.rd(i, 1);
                let c = self.rd(i, 2);
                let n = self.bin("and", "i32", &c, "31");
                let inv = self.bin("sub", "i32", "32", &n);
                let (p, q) = if m == M::Shld { ("shl", "lshr") } else { ("lshr", "shl") };
                let u = self.bin(p, "i32", &x, &n);
                let w = self.bin(q, "i32", &y, &inv);
                let o = self.bin("or", "i32", &u, &w);
                let nz = self.icmp("ne", "i32", &n, "0");
                let r = self.v(&format!("select i1 {}, i32 {}, i32 {}", nz, o, x));
                if bits != 32 { *self.unimpl.entry("shxd16".into()).or_insert(0) += 1; }
                self.wr(i, 0, &r);
                if !self.dead { self.cond_flag_store(&n, fk_val(FK::Logic, 32), &r); }
                self.flag = None;
            }
            M::Imul => {
                let (x, y, one) = match i.op_count() {
                    1 => { let x = self.rd(i, 0); (self.get("eax"), x, true) }
                    2 => (self.rd(i, 0), self.rd(i, 1), false),
                    _ => (self.rd(i, 1), self.rd(i, 2), false),
                };
                if one && bits != 32 { *self.unimpl.entry("imul1 narrow".into()).or_insert(0) += 1; }
                let sx = self.v(&format!("sext i32 {} to i64", x));
                let sy = self.v(&format!("sext i32 {} to i64", y));
                let p = self.bin("mul", "i64", &sx, &sy);
                let lo = self.trunc("i64", &p, "i32");
                if one {
                    self.put("eax", &lo);
                    let h = self.bin("lshr", "i64", &p, "32");
                    let hi = self.trunc("i64", &h, "i32");
                    self.put("edx", &hi);
                } else {
                    self.wr(i, 0, &lo);
                }
                if !self.dead {
                    let back = self.v(&format!("sext i32 {} to i64", lo));
                    let ov = self.icmp("ne", "i64", &p, &back);
                    let ovz = self.zext("i1", &ov, "i32");
                    self.putf("fk", &c32(fk_val(FK::Mulov, 32)));
                    self.putf("fr", &ovz);
                }
                self.flag = Some((FK::Mulov, 32));
            }
            M::Mul => {
                let x = self.rd(i, 0);
                let e = self.get("eax");
                let ze = self.zext("i32", &e, "i64");
                let zx = self.zext("i32", &x, "i64");
                let p = self.bin("mul", "i64", &ze, &zx);
                let lo = self.trunc("i64", &p, "i32");
                self.put("eax", &lo);
                let h = self.bin("lshr", "i64", &p, "32");
                let hi = self.trunc("i64", &h, "i32");
                self.put("edx", &hi);
                if !self.dead {
                    let ov = self.icmp("ne", "i32", &hi, "0");
                    let ovz = self.zext("i1", &ov, "i32");
                    self.putf("fk", &c32(fk_val(FK::Mulov, 32)));
                    self.putf("fr", &ovz);
                }
                self.flag = Some((FK::Mulov, 32));
            }
            M::Div | M::Idiv => {
                let x = self.rd(i, 0);
                match (m, bits) {
                    (_, 32) => {
                        let (e, d) = (self.get("eax"), self.get("edx"));
                        let ze = self.zext("i32", &e, "i64");
                        let zd = self.zext("i32", &d, "i64");
                        let hi = self.bin("shl", "i64", &zd, "32");
                        let n = self.bin("or", "i64", &hi, &ze);
                        let dv = if m == M::Div { self.zext("i32", &x, "i64") } else { self.v(&format!("sext i32 {} to i64", x)) };
                        let (qo, ro) = if m == M::Div { ("udiv", "urem") } else { ("sdiv", "srem") };
                        let q = self.bin(qo, "i64", &n, &dv);
                        let r = self.bin(ro, "i64", &n, &dv);
                        let q32 = self.trunc("i64", &q, "i32");
                        let r32 = self.trunc("i64", &r, "i32");
                        self.put("eax", &q32);
                        self.put("edx", &r32);
                    }
                    (M::Idiv, 16) => {
                        let (e, d) = (self.get("eax"), self.get("edx"));
                        let dl = self.mask(16, &d);
                        let dh = self.bin("shl", "i32", &dl, "16");
                        let el = self.mask(16, &e);
                        let n = self.bin("or", "i32", &dh, &el);
                        let t = self.trunc("i32", &x, "i16");
                        let dv = self.v(&format!("sext i16 {} to i32", t));
                        let q = self.bin("sdiv", "i32", &n, &dv);
                        let r = self.bin("srem", "i32", &n, &dv);
                        let ek = self.bin("and", "i32", &e, &c32(0xffff0000));
                        let qm = self.mask(16, &q);
                        let e2 = self.bin("or", "i32", &ek, &qm);
                        self.put("eax", &e2);
                        let dk = self.bin("and", "i32", &d, &c32(0xffff0000));
                        let rm = self.mask(16, &r);
                        let d2 = self.bin("or", "i32", &dk, &rm);
                        self.put("edx", &d2);
                    }
                    _ => {
                        *self.unimpl.entry(format!("{:?}{}", m, bits)).or_insert(0) += 1;
                        self.e("call void @hm_unimpl()");
                        self.term("unreachable");
                    }
                }
                self.flag = None;
            }
            M::Cwde => {
                let e = self.get("eax"); let t = self.trunc("i32", &e, "i16");
                let s = self.v(&format!("sext i16 {} to i32", t)); self.put("eax", &s);
            }
            M::Cdq => { let e = self.get("eax"); let s = self.bin("ashr", "i32", &e, "31"); self.put("edx", &s); }
            M::Cwd => {
                let (e, d) = (self.get("eax"), self.get("edx"));
                let t = self.trunc("i32", &e, "i16");
                let neg = self.icmp("slt", "i16", &t, "0");
                let fill = self.v(&format!("select i1 {}, i32 65535, i32 0", neg));
                let dk = self.bin("and", "i32", &d, &c32(0xffff0000));
                let d2 = self.bin("or", "i32", &dk, &fill);
                self.put("edx", &d2);
            }
            M::Bsr => {
                let s = self.rd(i, 1);
                let d = reg32(i.op0_register());
                let old = self.get(d);
                let z = self.v(&format!("call i32 @llvm.ctlz.i32(i32 {}, i1 false)", s));
                let b = self.bin("sub", "i32", "31", &z);
                let nz = self.icmp("ne", "i32", &s, "0");
                let r = self.v(&format!("select i1 {}, i32 {}, i32 {}", nz, b, old));
                self.put(d, &r);
                self.putf("fk", &c32(fk_val(FK::Logic, 32)));
                self.putf("fr", &s);
                self.flag = Some((FK::Logic, 32));
            }
            M::Bt => {
                if !self.dead {
                    let x = self.rd(i, 0);
                    let y = self.rd(i, 1);
                    let n = self.bin("and", "i32", &y, "31");
                    let s = self.bin("lshr", "i32", &x, &n);
                    let b = self.bin("and", "i32", &s, "1");
                    self.putf("fk", &c32(fk_val(FK::Bt, 32)));
                    self.putf("fr", &b);
                }
                self.flag = Some((FK::Bt, 32));
            }
            M::Xadd => {
                if !i.has_lock_prefix() || i.op0_kind() != OpKind::Memory { *self.unimpl.entry("xadd".into()).or_insert(0) += 1; }
                let p = self.mp(i);
                let r = reg32(i.op1_register());
                let b = self.get(r);
                let o = self.v(&format!("atomicrmw add ptr {}, i32 {} seq_cst", p, b));
                self.put(r, &o);
                let s = self.bin("add", "i32", &o, &b);
                self.setflags(FK::Add, 32, &o, &b, &s);
            }
            M::Cmpxchg => {
                let p = self.mp(i);
                let r = reg32(i.op1_register());
                let e = self.get("eax");
                let n = self.get(r);
                let pair = self.v(&format!("cmpxchg ptr {}, i32 {}, i32 {} seq_cst seq_cst", p, e, n));
                let o = self.v(&format!("extractvalue {{ i32, i1 }} {}, 0", pair));
                self.put("eax", &o);
                let s = self.bin("sub", "i32", &e, &o);
                self.setflags(FK::Sub, 32, &e, &o, &s);
            }
            M::Sahf => {
                let e = self.get("eax");
                let s = self.bin("lshr", "i32", &e, "8");
                let r = self.mask(8, &s);
                self.putf("fk", &c32(fk_val(FK::Sahf, 32)));
                self.putf("fr", &r);
                self.flag = Some((FK::Sahf, 32));
            }
            M::Cpuid => self.e("call void @hm_cpuid(ptr %eax, ptr %ebx, ptr %ecx, ptr %edx)"),
            M::Scasb | M::Cmpsb => {
                // repne scasb (strlen idiom) / repe cmpsb
                let (l1, l2, l3) = (self.label("R"), self.label("R"), self.label("R"));
                let c0 = self.get("ecx");
                let nz = self.icmp("ne", "i32", &c0, "0");
                let s = format!("br i1 {}, label %{}, label %{}", nz, l1, l3);
                self.term(&s);
                let _ = writeln!(self.out, "{}:", l1); self.open = true;
                let di = self.get("edi");
                let pd = self.v(&format!("inttoptr i32 {} to ptr", di));
                let bd = self.ld("i8", &pd);
                let y = self.zext("i8", &bd, "i32");
                let di2 = self.bin("add", "i32", &di, "1"); self.put("edi", &di2);
                let x = if m == M::Scasb {
                    let e = self.get("eax"); self.mask(8, &e)
                } else {
                    let si = self.get("esi");
                    let ps = self.v(&format!("inttoptr i32 {} to ptr", si));
                    let bs = self.ld("i8", &ps);
                    let si2 = self.bin("add", "i32", &si, "1"); self.put("esi", &si2);
                    self.zext("i8", &bs, "i32")
                };
                let c = self.get("ecx"); let c2 = self.bin("add", "i32", &c, "-1"); self.put("ecx", &c2);
                let more = self.icmp("ne", "i32", &c2, "0");
                let goon = self.icmp(if m == M::Scasb { "ne" } else { "eq" }, "i32", &x, &y);
                let both = self.bin("and", "i1", &more, &goon);
                let s = format!("br i1 {}, label %{}, label %{}", both, l1, l2);
                self.term(&s);
                let _ = writeln!(self.out, "{}:", l2); self.open = true;
                let d = self.bin("sub", "i32", &x, &y);
                let r = self.mask(8, &d);
                self.putf("fk", &c32(fk_val(FK::Sub, 8)));
                self.putf("fa", &x);
                self.putf("fb", &y);
                self.putf("fr", &r);
                self.begin(&l3);
                self.flag = None;
            }
            M::Stosd => self.rep_loop(false),
            M::Movsd if i.op_count() == 2 && i.op0_kind() == OpKind::MemoryESEDI => self.rep_loop(true),
            M::Movd | M::Movq | M::Movss | M::Movsd => {
                let xb = if matches!(m, M::Movd | M::Movss) { 32 } else { 64 };
                if i.op0_kind() == OpKind::Register && i.op0_register().is_xmm() {
                    let x = format!("X{}", i.op0_register().number());
                    let src = if i.op1_kind() == OpKind::Register && i.op1_register().is_xmm() {
                        let s = format!("X{}", i.op1_register().number());
                        self.getq(&s)
                    } else if xb == 64 { let p = self.mp(i); self.ld("i64", &p) }
                    else { let v = self.rd(i, 1); self.zext("i32", &v, "i64") };
                    self.putq(&x, &src);
                } else {
                    let x = format!("X{}", i.op1_register().number());
                    let v = self.getq(&x);
                    if xb == 64 { let p = self.mp(i); self.stm("i64", &v, &p); }
                    else { let t = self.trunc("i64", &v, "i32"); self.wr(i, 0, &t); }
                }
            }
            M::Cvttsd2si | M::Cvttss2si => {
                let src = if i.op1_kind() == OpKind::Register {
                    let x = format!("X{}", i.op1_register().number());
                    let q = self.getq(&x);
                    if m == M::Cvttsd2si { self.v(&format!("bitcast i64 {} to double", q)) } else {
                        let t = self.trunc("i64", &q, "i32");
                        let f = self.v(&format!("bitcast i32 {} to float", t));
                        self.v(&format!("fpext float {} to double", f))
                    }
                } else {
                    let p = self.mp(i);
                    if m == M::Cvttsd2si { self.ld("double", &p) } else {
                        let f = self.ld("float", &p);
                        self.v(&format!("fpext float {} to double", f))
                    }
                };
                let v = self.v(&format!("call i32 @hm_cvtt32(double {})", src));
                self.wr(i, 0, &v);
            }
            M::Setb | M::Setae | M::Sete | M::Setne | M::Setbe | M::Seta | M::Sets | M::Setns | M::Setp
            | M::Setnp | M::Setl | M::Setge | M::Setle | M::Setg | M::Seto | M::Setno => {
                let c = self.cond(i.condition_code());
                let v = self.zext("i1", &c, "i32");
                self.wr(i, 0, &v);
            }
            M::Cmovb | M::Cmovae | M::Cmove | M::Cmovne | M::Cmovbe | M::Cmova | M::Cmovs | M::Cmovns
            | M::Cmovp | M::Cmovnp | M::Cmovl | M::Cmovge | M::Cmovle | M::Cmovg | M::Cmovo | M::Cmovno => {
                let c = self.cond(i.condition_code());
                let v = self.rd(i, 1);
                let d = reg32(i.op0_register());
                let old = self.get(d);
                let r = self.v(&format!("select i1 {}, i32 {}, i32 {}", c, v, old));
                self.put(d, &r);
            }
            M::Jmp => match i.flow_control() {
                FlowControl::UnconditionalBranch => { let s = format!("br label %L_{:08x}", i.near_branch32()); self.term(&s); }
                _ => {
                    let t = self.rd(i, 0);
                    let bad = self.label("B");
                    let mut s = format!("switch i32 {}, label %{} [", t, bad);
                    if let Some(tab) = fc.tables.get(&a) {
                        let set: BTreeSet<u32> = tab.iter().copied().collect();
                        for x in set { let _ = write!(s, " i32 {}, label %L_{:08x}", c32(x), x); }
                    }
                    s.push_str(" ]");
                    self.term(&s);
                    let _ = writeln!(self.out, "{}:", bad); self.open = true;
                    let s = format!("call void @hm_bad_jump(i32 {}, i32 {})", c32(a), t);
                    self.e(&s);
                    self.term("unreachable");
                }
            },
            M::Call => match i.flow_control() {
                FlowControl::Call if self.pc_thunk_reg(i.near_branch32()).is_some() => {
                    let r = self.pc_thunk_reg(i.near_branch32()).unwrap();
                    self.put(r, &c32(i.next_ip32()));
                }
                FlowControl::Call if !self.p.by_addr.contains_key(&i.near_branch32())
                    && !self.p.img.imports.contains_key(&i.near_branch32()) => {
                    let s = format!("call void @hm_unknown_call(i32 {})", c32(i.near_branch32()));
                    self.e(&s);
                    self.term("unreachable");
                }
                FlowControl::Call => {
                    let (n, rd, imm) = self.call_target(i.near_branch32());
                    let rd = rd.max(Program::call_reads_st0(fc, k));
                    self.do_call(&format!("@{}", n));
                    self.after_call(rd, imm);
                }
                _ => {
                    let t = self.rd(i, 0);
                    let rd = Program::call_reads_st0(fc, k);
                    self.tls_put("hm_retimm", "0");
                    let f = self.v(&format!("call ptr @hm_icall(i32 {})", t));
                    self.do_call(&f);
                    self.after_call(rd, None);
                }
            },
            M::Ret => {
                if fc.ret_imm != 0 { self.tls_put("hm_retimm", &c32(fc.ret_imm)); }
                if fc.ret_depth == 1 && self.depth >= 1 {
                    let f = format!("F{}", self.depth - 1);
                    let v = self.getd(&f);
                    let p = self.tls("hm_fret");
                    let s = format!("store double {}, ptr {}", v, p);
                    self.e(&s);
                }
                let (e, d) = (self.get("eax"), self.get("edx"));
                let ze = self.zext("i32", &e, "i64");
                let zd = self.zext("i32", &d, "i64");
                let h = self.bin("shl", "i64", &zd, "32");
                let r = self.bin("or", "i64", &ze, &h);
                let s = format!("ret i64 {}", r);
                self.term(&s);
            }
            _ if i.flow_control() == FlowControl::ConditionalBranch => {
                let c = self.cond(i.condition_code());
                let next = self.label("N");
                let s = format!("br i1 {}, label %L_{:08x}, label %{}", c, i.near_branch32(), next);
                self.term(&s);
                let _ = writeln!(self.out, "{}:", next);
                self.open = true;
            }
            _ if format!("{:?}", m).starts_with('F') => self.x87(i),
            _ => self.unimpl_at(i),
        }
    }

    /// `if (n) { fk = kind; fr = r; }` for shifts by a register count.
    fn cond_flag_store(&mut self, n: &str, kind: u32, r: &str) {
        let nz = self.icmp("ne", "i32", n, "0");
        let (ofk, ofr) = (self.get("fk"), self.get("fr"));
        let fk = self.v(&format!("select i1 {}, i32 {}, i32 {}", nz, c32(kind), ofk));
        let fr = self.v(&format!("select i1 {}, i32 {}, i32 {}", nz, r, ofr));
        self.put("fk", &fk);
        self.put("fr", &fr);
    }

    /// rep stosd / rep movsd: `while (ecx) { ...; ecx--; }`
    fn rep_loop(&mut self, movs: bool) {
        let (h, b, x) = (self.label("R"), self.label("R"), self.label("R"));
        self.begin(&h);
        let c = self.get("ecx");
        let nz = self.icmp("ne", "i32", &c, "0");
        let s = format!("br i1 {}, label %{}, label %{}", nz, b, x);
        self.term(&s);
        let _ = writeln!(self.out, "{}:", b); self.open = true;
        let di = self.get("edi");
        let pd = self.v(&format!("inttoptr i32 {} to ptr", di));
        let v = if movs {
            let si = self.get("esi");
            let ps = self.v(&format!("inttoptr i32 {} to ptr", si));
            let v = self.ld("i32", &ps);
            let si2 = self.bin("add", "i32", &si, "4"); self.put("esi", &si2);
            v
        } else { self.get("eax") };
        self.stm("i32", &v, &pd);
        let di2 = self.bin("add", "i32", &di, "4"); self.put("edi", &di2);
        let c2 = self.bin("add", "i32", &c, "-1"); self.put("ecx", &c2);
        let s = format!("br label %{}", h);
        self.term(&s);
        let _ = writeln!(self.out, "{}:", x); self.open = true;
    }

    fn memf(&mut self, i: &Instruction) -> String {
        let p = self.mp(i);
        if i.memory_size().size() == 4 {
            let f = self.ld("float", &p);
            self.v(&format!("fpext float {} to double", f))
        } else { self.ld("double", &p) }
    }

    fn x87(&mut self, i: &Instruction) {
        use Mnemonic as M;
        let m = i.mnemonic();
        let d = self.depth;
        let top = format!("F{}", d - 1);
        match m {
            M::Fld | M::Fild | M::Fld1 | M::Fldz => {
                let v = match m {
                    M::Fld if i.op0_kind() == OpKind::Memory => self.memf(i),
                    M::Fld => { let s = self.st(i.op0_register()); self.getd(&s) }
                    M::Fild => {
                        let b = i.memory_size().size() * 8;
                        let p = self.mp(i);
                        let x = self.ld(&format!("i{}", b), &p);
                        self.v(&format!("sitofp i{} {} to double", b, x))
                    }
                    M::Fld1 => "1.0".into(),
                    _ => "0.0".into(),
                };
                let r = format!("F{}", self.depth);
                self.putd(&r, &v);
                self.depth += 1;
            }
            M::Fst | M::Fstp => {
                let v = self.getd(&top);
                if i.op0_kind() == OpKind::Memory {
                    let p = self.mp(i);
                    if i.memory_size().size() == 4 {
                        let f = self.v(&format!("fptrunc double {} to float", v));
                        self.stm("float", &f, &p);
                    } else { self.stm("double", &v, &p); }
                } else {
                    let dst = self.st(i.op0_register());
                    if dst != top { self.putd(&dst, &v); }
                }
                if m == M::Fstp { self.depth -= 1; }
            }
            M::Fistp | M::Fist => {
                let b = i.memory_size().size() * 8;
                let v = self.getd(&top);
                let r = self.v(&format!("call i{} @hm_fist{}(double {})", if b == 64 { 64 } else { 32 }, b, v));
                let p = self.mp(i);
                let x = if b == 16 { self.trunc("i32", &r, "i16") } else { r };
                self.stm(&format!("i{}", b), &x, &p);
                if m == M::Fistp { self.depth -= 1; }
            }
            M::Fxch => {
                let o = self.st(i.op1_register());
                let (a, b) = (self.getd(&top), self.getd(&o));
                self.putd(&top, &b);
                self.putd(&o, &a);
            }
            M::Fadd | M::Fsub | M::Fsubr | M::Fmul | M::Fdiv | M::Fdivr
            | M::Faddp | M::Fsubp | M::Fsubrp | M::Fmulp | M::Fdivp | M::Fdivrp => {
                let (dst, src) = if i.op0_kind() == OpKind::Memory {
                    let s = self.memf(i);
                    (top.clone(), s)
                } else if i.op_count() == 2 {
                    let dn = self.st(i.op0_register());
                    let sn = self.st(i.op1_register());
                    let s = self.getd(&sn);
                    (dn, s)
                } else {
                    let sn = self.st(i.op0_register());
                    let s = self.getd(&sn);
                    (top.clone(), s)
                };
                let dv = self.getd(&dst);
                let r = match m {
                    M::Fadd | M::Faddp => self.bin("fadd", "double", &dv, &src),
                    M::Fsub | M::Fsubp => self.bin("fsub", "double", &dv, &src),
                    M::Fsubr | M::Fsubrp => self.bin("fsub", "double", &src, &dv),
                    M::Fmul | M::Fmulp => self.bin("fmul", "double", &dv, &src),
                    M::Fdiv | M::Fdivp => self.bin("fdiv", "double", &dv, &src),
                    _ => self.bin("fdiv", "double", &src, &dv),
                };
                self.putd(&dst, &r);
                if matches!(m, M::Faddp | M::Fsubp | M::Fsubrp | M::Fmulp | M::Fdivp | M::Fdivrp) { self.depth -= 1; }
            }
            M::Fucomi | M::Fucomip | M::Fcomi | M::Fcomip => {
                if !self.dead {
                    let o = self.st(i.op1_register());
                    let (a, b) = (self.getd(&top), self.getd(&o));
                    self.putf("fk", &c32(fk_val(FK::Fcmp, 32)));
                    self.putfd("fda", &a);
                    self.putfd("fdb", &b);
                }
                self.flag = Some((FK::Fcmp, 32));
                if matches!(m, M::Fucomip | M::Fcomip) { self.depth -= 1; }
            }
            M::Fchs | M::Fabs | M::Fsqrt | M::Frndint => {
                let v = self.getd(&top);
                let r = match m {
                    M::Fchs => self.v(&format!("fneg double {}", v)),
                    M::Fabs => self.v(&format!("call double @llvm.fabs.f64(double {})", v)),
                    M::Fsqrt => self.v(&format!("call double @llvm.sqrt.f64(double {})", v)),
                    _ => self.v(&format!("call double @hm_frndint(double {})", v)),
                };
                self.putd(&top, &r);
            }
            M::Fprem | M::Fprem1 => {
                let b = format!("F{}", d - 2);
                let (x, y) = (self.getd(&top), self.getd(&b));
                let r = if m == M::Fprem { self.bin("frem", "double", &x, &y) }
                    else { self.v(&format!("call double @remainder(double {}, double {})", x, y)) };
                self.putd(&top, &r);
                self.tls_put("hm_fsw", "0");
            }
            M::Fcmovb | M::Fcmove | M::Fcmovbe | M::Fcmovu | M::Fcmovnb | M::Fcmovne | M::Fcmovnbe | M::Fcmovnu => {
                let c = self.cond(Self::fcc(m));
                let o = self.st(i.op1_register());
                let (a, b) = (self.getd(&o), self.getd(&top));
                let r = self.v(&format!("select i1 {}, double {}, double {}", c, a, b));
                self.putd(&top, &r);
            }
            M::Fldcw => {
                let p = self.mp(i);
                let x = self.ld("i16", &p);
                let z = self.zext("i16", &x, "i32");
                // Hardware keeps bits 0x1f3f and always reads bit 6 back as 1 (fldcw 0x133f -> fnstcw 0x137f).
                let m = self.v(&format!("and i32 {}, 7999", z));
                let w = self.v(&format!("or i32 {}, 64", m));
                self.tls_put("hm_fpcw", &w);
            }
            M::Fnstcw => {
                let v = self.tls_get("hm_fpcw");
                let t = self.trunc("i32", &v, "i16");
                let p = self.mp(i);
                self.stm("i16", &t, &p);
            }
            M::Fnstsw => { let v = self.tls_get("hm_fsw"); self.wr(i, 0, &v); }
            _ => self.unimpl_at(i),
        }
        if self.depth < 0 || self.depth > 8 { self.depth = self.depth.clamp(0, 8); }
    }
}
