//! i386 ELF image: sections, function symbols, PLT import stubs.

use object::elf;
use object::read::elf::{ElfFile32, Rel, SectionHeader, Sym};
use object::{Endianness, Object, ObjectSection, ObjectSymbol, SymbolKind};
use std::collections::BTreeMap;

pub struct Section {
    pub name: String,
    pub addr: u32,
    pub size: u32,
    pub data: Vec<u8>, // empty for NOBITS
    pub exec: bool,
    pub write: bool,
}

#[derive(Clone)]
pub struct Func {
    pub name: String,
    pub addr: u32,
    pub size: u32,
}

pub struct Image {
    pub sections: Vec<Section>,
    pub funcs: Vec<Func>,                 // sorted by addr, deduped
    pub imports: BTreeMap<u32, String>,   // PLT stub addr -> import name
    pub got_imports: BTreeMap<u32, String>, // GOT slot -> import name (R_386_GLOB_DAT / JUMP_SLOT)
    pub data_imports: BTreeMap<u32, String>, // R_386_COPY target -> name
    pub entry: u32,
}

impl Image {
    pub fn load(bytes: &[u8]) -> Image {
        let file: ElfFile32<Endianness> = ElfFile32::parse(bytes).expect("not an ELF32 file");
        let endian = file.endian();
        let mut sections = Vec::new();
        for s in file.sections() {
            let hdr = s.elf_section_header();
            let flags = hdr.sh_flags(endian);
            if flags & elf::SHF_ALLOC == 0 {
                continue;
            }
            let nobits = hdr.sh_type(endian) == elf::SHT_NOBITS;
            sections.push(Section {
                name: s.name().unwrap_or("").to_string(),
                addr: s.address() as u32,
                size: s.size() as u32,
                data: if nobits { Vec::new() } else { s.data().unwrap().to_vec() },
                exec: flags & elf::SHF_EXECINSTR != 0,
                write: flags & elf::SHF_WRITE != 0,
            });
        }

        let mut funcs: Vec<Func> = file
            .symbols()
            .filter(|s| s.kind() == SymbolKind::Text && s.address() != 0 && s.size() > 0)
            .map(|s| Func {
                name: s.name().unwrap_or("").to_string(),
                addr: s.address() as u32,
                size: s.size() as u32,
            })
            .collect();
        funcs.sort_by_key(|f| (f.addr, std::cmp::Reverse(f.size)));
        funcs.dedup_by_key(|f| f.addr);

        // Relocations against the dynamic symbol table.
        let mut got_imports = BTreeMap::new();
        let mut data_imports = BTreeMap::new();
        let table = file.elf_section_table();
        for sh in table.iter() {
            if sh.sh_type(endian) != elf::SHT_REL {
                continue;
            }
            let rels: &[elf::Rel32<Endianness>] = sh.data_as_array(endian, bytes).unwrap();
            let link = object::SectionIndex(sh.sh_link(endian) as usize);
            let symtab = table.symbol_table_by_index(endian, bytes, link).unwrap();
            for r in rels {
                let ty = r.r_type(endian);
                let si = r.r_sym(endian);
                if si == 0 {
                    continue;
                }
                let sym = symtab.symbol(object::SymbolIndex(si as usize)).unwrap();
                let name = String::from_utf8_lossy(sym.name(endian, symtab.strings()).unwrap()).to_string();
                let off = r.r_offset(endian);
                match ty {
                    elf::R_386_JMP_SLOT | elf::R_386_GLOB_DAT | elf::R_386_32 => {
                        got_imports.insert(off, name);
                    }
                    elf::R_386_COPY => {
                        data_imports.insert(off, name);
                    }
                    _ => {}
                }
            }
        }

        // PLT stubs: `jmp dword ptr [got]` at plt + 16*k.
        let mut imports = BTreeMap::new();
        if let Some(plt) = sections.iter().find(|s| s.name == ".plt") {
            let mut off = 16usize;
            while off + 6 <= plt.data.len() {
                let d = &plt.data[off..];
                if d[0] == 0xff && d[1] == 0x25 {
                    let got = u32::from_le_bytes([d[2], d[3], d[4], d[5]]);
                    if let Some(n) = got_imports.get(&got) {
                        imports.insert(plt.addr + off as u32, n.clone());
                    }
                }
                off += 16;
            }
        }

        let mut img = Image { sections, funcs, imports, got_imports, data_imports, entry: file.entry() as u32 };
        img.apply_fixes();
        img
    }

    /// Fixes to the game's own code, found by function symbol + byte pattern (GOG and Steam are separate builds).
    /// Each runs before lifting; a fix whose function is missing is reported, never guessed at another address.
    fn apply_fixes(&mut self) {
        // gml::string_upper/lower: std::transform(wstring, back_inserter, short (*)(short)) stores the callback's
        // short result into a 32-bit wchar_t with movsx, so U+8000..U+FFFF (all Hangul) become 0xFFFFxxxx and draw
        // as the font's fallback glyph. Windows (16-bit wchar_t) never sign-extends. movsx r32,m16 -> movzx.
        const TRANSFORM_SS: &str = "_ZSt9transformIN9__gnu_cxx17__normal_iteratorIPKwSbIwSt11char_traitsIwESaIwEEEESt20back_insert_iteratorIS7_EPFssEET0_T_SE_SD_T1_";
        let Some(f) = self.funcs.iter().find(|f| f.name == TRANSFORM_SS).cloned() else {
            eprintln!("hmlift: fix wide-case: {} not found", TRANSFORM_SS);
            return;
        };
        let Some(s) = self.sections.iter_mut().find(|s| f.addr >= s.addr && f.addr < s.addr + s.size) else { return };
        let o = (f.addr - s.addr) as usize;
        let body = &mut s.data[o..o + f.size as usize];
        // movsx r32, [ebp+disp8] (0f bf /r, mod 01 rm 101) directly followed by a 32-bit store (89): the result store
        let mut n = 0;
        for i in 0..body.len().saturating_sub(4) {
            if body[i] == 0x0f && body[i + 1] == 0xbf && body[i + 2] & 0xc7 == 0x45 && body[i + 4] == 0x89 {
                body[i + 1] = 0xb7;
                n += 1;
            }
        }
        if n != 1 {
            eprintln!("hmlift: fix wide-case: {} matches in {:#x} (expected 1)", n, f.addr);
        }
    }

    pub fn section_at(&self, addr: u32) -> Option<&Section> {
        self.sections.iter().find(|s| addr >= s.addr && addr < s.addr + s.size)
    }

    pub fn bytes_at(&self, addr: u32, len: u32) -> Option<&[u8]> {
        let s = self.section_at(addr)?;
        if s.data.is_empty() {
            return None;
        }
        let o = (addr - s.addr) as usize;
        let e = (o + len as usize).min(s.data.len());
        Some(&s.data[o..e])
    }

    pub fn read_u32(&self, addr: u32) -> Option<u32> {
        let b = self.bytes_at(addr, 4)?;
        (b.len() == 4).then(|| u32::from_le_bytes([b[0], b[1], b[2], b[3]]))
    }
}
