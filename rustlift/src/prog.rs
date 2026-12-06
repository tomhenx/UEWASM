// Function discovery for one module (roots, regions, jump tables).
use iced_x86::{Code, Decoder, DecoderOptions, FlowControl, Instruction, InstructionInfoFactory, Mnemonic, OpAccess, OpKind, Register};
use std::collections::{BTreeSet, HashMap, HashSet};

use crate::func::{mn, reg_info};

pub struct Module {
    pub base: u64,
    pub bits: u32,
    pub img: &'static [u8],
    pub image_size: u64,
    pub entry_rva: u64,
    pub sections: Vec<(u64, u64, bool)>,
    pub functions: Vec<(u64, u64)>,
    pub unwind: HashSet<u64>,
    pub family: HashMap<u64, u64>,
    pub exports: Vec<u64>,
    pub tls_callbacks: Vec<u64>,
    pub relocs: Vec<u64>,
    pub sj_slots: HashSet<u64>,
    /// 32-bit C++ try/catch: functions that get a host setjmp (start -> frame pointer offset) and catch continuations
    pub eh_starts: HashMap<u64, u64>,
    pub eh_conts: Vec<u64>,
}

pub struct Program {
    pub m: Module,
    pub text: Vec<(u64, u64)>,
    pub roots: HashSet<u64>,
    pub starts: Vec<u64>,
    pub ends: HashMap<u64, u64>,
    pub jt: HashMap<u64, Vec<u64>>,
    pub order: Vec<u64>,
    pub blocks: HashMap<u64, BTreeSet<u64>>,
    pub sj_funcs: HashSet<u64>,
    /// 32-bit: call targets whose flags are read after they return (find_flag_returns)
    pub flag_ret: HashSet<u64>,
    /// 32-bit: bytes pushed for each indirect call, by return address
    pub call_args: Vec<(u64, u32)>,
    /// relocated slots (rvas): in 32-bit modules with relocations they mark jump-table entries exactly
    pub relocset: HashSet<u64>,
    /// bases of the relative jump tables found (lea rB, [table]): data inside .text, never a function start
    pub jt_bases: HashSet<u64>,
    pub ptr: u64,
    funcs_sorted: Vec<(u64, u64)>,
}

fn fs_load(ins: &Instruction) -> bool {
    ins.mnemonic() == Mnemonic::Mov && ins.op0_kind() == OpKind::Register && ins.op0_register() == Register::EAX
        && ins.op1_kind() == OpKind::Memory && ins.memory_segment() == Register::FS
}

/// part of a 32-bit MSVC prologue: frame, saved registers, locals, EH registration, /GS cookie
fn prologue_ins(ins: &Instruction, prev: Option<&Instruction>) -> bool {
    let imm = |k: OpKind| k == OpKind::Immediate8to32 || k == OpKind::Immediate32;
    let k0 = ins.op0_kind();
    match ins.mnemonic() {
        Mnemonic::Push => {
            if k0 == OpKind::Register {
                let r = ins.op0_register();
                if matches!(r, Register::EBP | Register::EBX | Register::ESI | Register::EDI | Register::ECX) {
                    return true;
                }
                return r == Register::EAX && prev.map_or(false, |p| fs_load(p) || (p.mnemonic() == Mnemonic::Xor
                    && p.op0_kind() == OpKind::Register && p.op0_register() == Register::EAX));
            }
            if imm(k0) {
                let v = ins.immediate(0) & 0xFFFF_FFFF;
                return v == 0xFFFF_FFFF || v == 0xFFFF_FFFE || prev.map_or(false, |p| p.mnemonic() == Mnemonic::Push && imm(p.op0_kind()));
            }
            false
        }
        Mnemonic::Mov => {
            if k0 == OpKind::Register && ins.op0_register() == Register::EBP {
                return ins.op1_kind() == OpKind::Register && ins.op1_register() == Register::ESP;
            }
            if k0 == OpKind::Register && ins.op0_register() == Register::EAX && ins.op1_kind() == OpKind::Memory {
                return ins.memory_segment() == Register::FS || (ins.memory_base() == Register::None && ins.memory_index() == Register::None);
            }
            if k0 == OpKind::Memory && ins.op1_kind() == OpKind::Register && ins.op1_register() == Register::EAX {
                return ins.memory_segment() == Register::FS || matches!(ins.memory_base(), Register::EBP | Register::ESP);
            }
            false
        }
        Mnemonic::Sub => k0 == OpKind::Register && ins.op0_register() == Register::ESP && imm(ins.op1_kind()),
        Mnemonic::Xor => k0 == OpKind::Register && ins.op0_register() == Register::EAX && ins.op1_kind() == OpKind::Register
            && matches!(ins.op1_register(), Register::EBP | Register::ESP),
        Mnemonic::Lea => k0 == OpKind::Register && ins.op0_register() == Register::EAX && matches!(ins.memory_base(), Register::EBP | Register::ESP),
        _ => false,
    }
}

pub fn decode_at(bits: u32, base: u64, img: &[u8], a: u64) -> Instruction {
    let rva = a.wrapping_sub(base);
    if rva >= img.len() as u64 {
        return Instruction::default();
    }
    let r = rva as usize;
    let end = (r + 16).min(img.len());
    let mut d = Decoder::with_ip(bits, &img[r..end], a, DecoderOptions::NONE);
    d.decode()
}

impl Program {
    pub fn new(m: Module) -> Program {
        let text: Vec<(u64, u64)> = m.sections.iter().filter(|s| s.2).map(|s| (s.0, s.1)).collect();
        let mut funcs_sorted = m.functions.clone();
        funcs_sorted.sort();
        let ptr = (m.bits / 8) as u64;
        let mut p = Program {
            m, text, roots: HashSet::new(), starts: vec![], ends: HashMap::new(), jt: HashMap::new(), order: vec![],
            blocks: HashMap::new(), sj_funcs: HashSet::new(), flag_ret: HashSet::new(), call_args: vec![], ptr, funcs_sorted, relocset: HashSet::new(), jt_bases: HashSet::new(),
        };
        p.relocset = p.m.relocs.iter().copied().collect();
        if p.m.bits == 32 {
            p.sj_funcs = p.find_setjmp32();
        }
        p
    }

    fn find_setjmp32(&self) -> HashSet<u64> {
        let sig: [u8; 19] = [0x8B, 0x54, 0x24, 0x04, 0x89, 0x2A, 0x89, 0x5A, 0x04, 0x89, 0x7A, 0x08, 0x89, 0x72, 0x0C, 0x89, 0x62, 0x10, 0];
        let sig = &sig[..18];
        let mut found = HashSet::new();
        for &(rva, vsize) in &self.text {
            let s = rva as usize;
            let e = ((rva + vsize) as usize).min(self.m.img.len());
            if s >= e {
                continue;
            }
            let blob = &self.m.img[s..e];
            if blob.len() < sig.len() {
                continue;
            }
            for i in 0..=blob.len() - sig.len() {
                if &blob[i..i + sig.len()] == sig {
                    found.insert(self.m.base + rva + i as u64);
                }
            }
        }
        found
    }

    pub fn is_setjmp(&self, t: u64) -> bool {
        if self.m.sj_slots.contains(&t) {
            return true;
        }
        let o = t.wrapping_sub(self.m.base);
        let img = self.m.img;
        if (o as i64) >= 0 && (o as usize) + 6 < img.len() && img[o as usize] == 0xFF && img[o as usize + 1] == 0x25 {
            let o = o as usize;
            let d = i32::from_le_bytes([img[o + 2], img[o + 3], img[o + 4], img[o + 5]]) as i64;
            return self.m.sj_slots.contains(&((t as i64 + 6 + d) as u64));
        }
        false
    }

    pub fn fam(&self, a: u64) -> Option<u64> {
        let rva = a.wrapping_sub(self.m.base) as i64;
        let i = self.funcs_sorted.partition_point(|f| (f.0 as i64) <= rva);
        if i == 0 {
            return None;
        }
        let (b, e) = self.funcs_sorted[i - 1];
        if !((b as i64) <= rva && rva < e as i64) {
            return None;
        }
        Some(*self.m.family.get(&b).unwrap_or(&b))
    }

    pub fn func_start(&self, a: u64) -> bool {
        let rva = a.wrapping_sub(self.m.base);
        self.m.unwind.contains(&rva) && *self.m.family.get(&rva).unwrap_or(&rva) == rva
    }

    pub fn in_code(&self, a: u64) -> bool {
        let rva = a.wrapping_sub(self.m.base) as i64;
        self.text.iter().any(|&(s, v)| (s as i64) <= rva && rva < (s + v) as i64)
    }

    pub fn decode(&self, cache: &mut HashMap<u64, Instruction>, a: u64) -> Instruction {
        if let Some(i) = cache.get(&a) {
            return *i;
        }
        let i = decode_at(self.m.bits, self.m.base, self.m.img, a);
        cache.insert(a, i);
        i
    }

    pub fn flags_live(&self, cache: &mut HashMap<u64, Instruction>, a: u64) -> bool {
        let mut live = true;
        let mut written: u32 = 0;
        let mut p = a;
        for _ in 0..64 {
            let ins = self.decode(cache, p);
            if ins.code() == Code::INVALID {
                break;
            }
            if ins.rflags_read() & 0x3F & !written != 0 {
                break;
            }
            written |= ins.rflags_modified();
            let fc = ins.flow_control();
            if (written & 0x3F) == 0x3F || fc == FlowControl::Call || fc == FlowControl::Return {
                live = false;
                break;
            }
            if fc != FlowControl::Next {
                break;
            }
            p = ins.next_ip();
        }
        live
    }

    /// code at a reads the status flags before writing them, along straight-line code (no jumps or calls followed):
    /// a call there has to hand the caller's flags over
    pub fn flags_read_first(&self, cache: &mut HashMap<u64, Instruction>, a: u64) -> bool {
        let mut written: u32 = 0;
        let mut p = a;
        for _ in 0..64 {
            let ins = self.decode(cache, p);
            if ins.code() == Code::INVALID {
                return false;
            }
            if ins.rflags_read() & 0x3F & !written != 0 {
                return true;
            }
            written |= ins.rflags_modified();
            if (written & 0x3F) == 0x3F || ins.flow_control() != FlowControl::Next {
                return false;
            }
            p = ins.next_ip();
        }
        false
    }

    /// after a call returns to a, the callee's flags are read: by the next instructions, or by code the next call
    /// hands them to (the CRT's x87 helpers return results in the flags: _CIlog checks its argument that way)
    pub fn flags_live_after_call(&self, cache: &mut HashMap<u64, Instruction>, a: u64) -> bool {
        let mut written: u32 = 0;
        let mut p = a;
        for _ in 0..64 {
            let ins = self.decode(cache, p);
            if ins.code() == Code::INVALID {
                return false;
            }
            if ins.rflags_read() & 0x3F & !written != 0 {
                return true;
            }
            written |= ins.rflags_modified();
            if (written & 0x3F) == 0x3F {
                return false;
            }
            let fc = ins.flow_control();
            if fc == FlowControl::Call {
                let near = matches!(ins.op_kind(0), OpKind::NearBranch32 | OpKind::NearBranch64);
                return near && written & 0x3F == 0 && !self.func_start(ins.near_branch_target())
                    && self.flags_read_first(cache, ins.near_branch_target());
            }
            if fc != FlowControl::Next {
                return false;
            }
            p = ins.next_ip();
        }
        false
    }

    /// bytes pushed for each call through a register or vtable in the block at lab: counted from the end of the
    /// function's prologue, the block's start or the last call
    fn site_args(&self, cache: &mut HashMap<u64, Instruction>, root: u64, lab: u64, labels: &BTreeSet<u64>, out: &mut Vec<(u64, u32)>) {
        let (mut a, mut n, mut prologue) = (lab, 0u64, lab == root);
        let mut prev: Option<Instruction> = None;
        for _ in 0..4096 {
            let ins = self.decode(cache, a);
            if ins.code() == Code::INVALID {
                return;
            }
            let fc = ins.flow_control();
            if prologue && prologue_ins(&ins, prev.as_ref()) {
                prev = Some(ins);
            } else {
                prologue = false;
                let k0 = if ins.op_count() > 0 { Some(ins.op0_kind()) } else { None };
                let esp = k0 == Some(OpKind::Register) && ins.op0_register() == Register::ESP;
                if fc == FlowControl::Call || fc == FlowControl::IndirectCall {
                    if fc == FlowControl::IndirectCall
                        && (k0 == Some(OpKind::Register) || (k0 == Some(OpKind::Memory) && ins.memory_base() != Register::None)) {
                        out.push((ins.next_ip(), n as u32));
                    }
                    n = 0;
                } else if ins.mnemonic() == Mnemonic::Push {
                    n += 4;
                } else if ins.mnemonic() == Mnemonic::Pop {
                    n = n.saturating_sub(4);
                } else if matches!(ins.mnemonic(), Mnemonic::Sub | Mnemonic::Add) && esp
                    && matches!(ins.op1_kind(), OpKind::Immediate8to32 | OpKind::Immediate32) {
                    let v = ins.immediate(1) & 0xFFFF_FFFF;
                    n = if ins.mnemonic() == Mnemonic::Sub { n + v } else { n.saturating_sub(v) };
                } else if esp || ins.mnemonic() == Mnemonic::Leave {
                    n = 0;
                }
            }
            if fc != FlowControl::Next && fc != FlowControl::Call && fc != FlowControl::IndirectCall {
                return;
            }
            a = ins.next_ip();
            if labels.contains(&a) {
                return;
            }
        }
    }

    /// 32-bit: every direct call target whose flags are read after it returns (its rets then hand them over), and the
    /// bytes pushed for each indirect call (call_args)
    pub fn find_flag_returns(&mut self) {
        let mut cache = HashMap::new();
        let mut sites = vec![];
        let mut roots: Vec<u64> = self.blocks.keys().copied().collect();
        roots.sort();
        for r in roots {
            let labels = &self.blocks[&r];
            for &lab in labels {
                self.site_args(&mut cache, r, lab, labels, &mut sites);
            }
        }
        self.call_args = sites;
        let mut out = HashSet::new();
        for labels in self.blocks.values() {
            for &lab in labels {
                let mut a = lab;
                for _ in 0..4096 {
                    let ins = self.decode(&mut cache, a);
                    if ins.code() == Code::INVALID {
                        break;
                    }
                    let fc = ins.flow_control();
                    if fc == FlowControl::Call && matches!(ins.op_kind(0), OpKind::NearBranch32 | OpKind::NearBranch64)
                        && self.flags_live_after_call(&mut cache, ins.next_ip()) {
                        out.insert(ins.near_branch_target());
                    }
                    if fc != FlowControl::Next && fc != FlowControl::Call {
                        break;
                    }
                    a = ins.next_ip();
                    if labels.contains(&a) {
                        break;
                    }
                }
            }
        }
        self.flag_ret = out;
    }

    fn rd_ptr(&self, rva: u64) -> u64 {
        let r = rva as usize;
        let img = self.m.img;
        if self.ptr == 8 {
            if r + 8 > img.len() { return 0; }
            u64::from_le_bytes(img[r..r + 8].try_into().unwrap())
        } else {
            if r + 4 > img.len() { return 0; }
            u32::from_le_bytes(img[r..r + 4].try_into().unwrap()) as u64
        }
    }

    fn u32_at(&self, p: usize) -> u32 {
        u32::from_le_bytes(self.m.img[p..p + 4].try_into().unwrap())
    }

    fn insort(&mut self, t: u64) {
        let i = self.starts.partition_point(|&x| x <= t);
        self.starts.insert(i, t);
    }

    /// 32-bit images without a function table sometimes keep pointer tables inside .text (the CRT's initializer lists
    /// in msvcr90, for one): a relocated pointer there counts when it is aligned and its target follows a ret or padding,
    /// as a function start does (jump-table case labels usually don't).
    fn code_table_target(&self, site: u64, v: u64) -> bool {
        if self.m.bits != 32 || site & 3 != 0 {
            return false;
        }
        let t = v.wrapping_sub(self.m.base) as usize;
        let img = self.m.img;
        if t < 3 || t > img.len() {
            return false;
        }
        if matches!(img[t - 1], 0xCC | 0x90 | 0xC3) || img[t - 3] == 0xC2 {
            return true;
        }
        // zero alignment padding (msvcrt): only on a 16-byte boundary after four zero bytes
        t % 16 == 0 && t >= 4 && img[t - 4..t] == [0, 0, 0, 0]
    }

    pub fn discover(&mut self) {
        let base = self.m.base;
        // a chained unwind entry (code the compiler moved out of its function: shrink-wrapped prologues, cold paths) is
        // lifted inside the function it belongs to, not as a function of its own reached by tail calls
        for &(b, e) in &self.m.functions.clone() {
            if *self.m.family.get(&b).unwrap_or(&b) != b {
                continue;
            }
            self.roots.insert(base + b);
            self.ends.insert(base + b, base + e);
        }
        self.roots.insert(base + self.m.entry_rva);
        for cb in self.m.tls_callbacks.clone() {
            self.roots.insert(base + cb);
        }
        // where a C++ catch resumes: entered from the runtime with the catching function's frame (rt_eh_land)
        for t in self.m.eh_conts.clone() {
            if self.in_code(t) {
                self.roots.insert(t);
            }
        }
        for rva in self.m.exports.clone() {
            if self.in_code(base + rva) {
                self.roots.insert(base + rva);
            }
        }
        for rva in self.m.relocs.clone() {
            let v = self.rd_ptr(rva);
            if self.in_code(v) && (!self.in_code(base + rva) || self.code_table_target(rva, v)) {
                self.roots.insert(v);
            }
        }
        if self.m.bits == 32 {
            self.data_pointers();
        }
        let mut s: Vec<u64> = self.roots.iter().copied().collect();
        s.sort();
        self.starts = s.clone();
        let mut work = s;
        let mut seen = HashSet::new();
        let mut cache = HashMap::new();
        while let Some(r) = work.pop() {
            if !seen.insert(r) {
                continue;
            }
            let (labels, extra) = self.scan(&mut cache, r);
            self.set_block(r, labels);
            for t in extra {
                if !self.roots.contains(&t) {
                    self.roots.insert(t);
                    self.insort(t);
                    work.push(t);
                }
            }
        }
        for _ in 0..100 {
            let stale: Vec<u64> = self.order.iter().copied()
                .filter(|r| self.blocks[r].iter().any(|l| l != r && self.roots.contains(l))).collect();
            if stale.is_empty() {
                break;
            }
            for r in stale {
                let (labels, extra) = self.scan(&mut cache, r);
                self.set_block(r, labels);
                for t in extra {
                    if !self.roots.contains(&t) {
                        work.push(t);
                    }
                }
            }
            while let Some(r) = work.pop() {
                if self.roots.contains(&r) && self.blocks.contains_key(&r) {
                    continue;
                }
                if self.roots.insert(r) {
                    self.insort(r);
                } else if !self.starts.binary_search(&r).is_ok() {
                    self.insort(r);
                }
                let (labels, extra) = self.scan(&mut cache, r);
                self.set_block(r, labels);
                for t in extra {
                    if !self.roots.contains(&t) {
                        work.push(t);
                    }
                }
            }
        }
    }

    fn set_block(&mut self, r: u64, labels: BTreeSet<u64>) {
        if self.blocks.insert(r, labels).is_none() {
            self.order.push(r);
        }
    }

    fn data_pointers(&mut self) {
        let base = self.m.base;
        let lo = self.text.iter().map(|t| t.0).min().unwrap_or(0) + base;
        let hi = self.text.iter().map(|t| t.0 + t.1).max().unwrap_or(0) + base;
        let secs = self.m.sections.clone();
        for (rva, vsize, exec) in secs {
            if exec {
                continue;
            }
            let s = rva as usize;
            let e = ((rva + vsize) as usize).min(self.m.img.len());
            if e < s + 4 {
                continue;
            }
            let mut o = s;
            while o + 4 <= e {
                let v = self.u32_at(o) as u64;
                if lo <= v && v < hi && self.in_code(v) {
                    self.roots.insert(v);
                }
                o += 4;
            }
        }
    }

    fn region_end(&self, r: u64) -> u64 {
        if let Some(e) = self.ends.get(&r) {
            return *e;
        }
        let i = self.starts.partition_point(|&x| x <= r);
        let mut nxt = if i < self.starts.len() { self.starts[i] } else { r + 0x100000 };
        let rva = r.wrapping_sub(self.m.base);
        for &(s, v) in &self.text {
            if s <= rva && rva < s + v {
                nxt = nxt.min(self.m.base + s + v);
            }
        }
        nxt
    }

    fn window(&self, ins: &Instruction) -> Vec<Instruction> {
        let mut best: Vec<Instruction> = vec![];
        for back in (1..=96u64).rev() {
            let a = ins.ip().wrapping_sub(back);
            let rva = a.wrapping_sub(self.m.base) as i64;
            if rva < 0 {
                continue;
            }
            let r = rva as usize;
            if r >= self.m.img.len() {
                continue;
            }
            let end = (r + back as usize + 16).min(self.m.img.len());
            let mut d = Decoder::with_ip(self.m.bits, &self.m.img[r..end], a, DecoderOptions::NONE);
            let mut got = vec![];
            while d.can_decode() {
                let x = d.decode();
                if x.ip() >= ins.ip() || x.code() == Code::INVALID {
                    break;
                }
                got.push(x);
            }
            if !got.is_empty() && got.last().unwrap().next_ip() == ins.ip() && got.len() > best.len() {
                best = got;
                if best.len() >= 12 {
                    break;
                }
            }
        }
        let k = best.len().saturating_sub(11);
        let mut out: Vec<Instruction> = best[k..].to_vec();
        out.push(*ins);
        out
    }

    /// seed: (rB, table, limit) from a rip-relative lea outside the window (far_table_reg). The table ends by limit (the
    /// next thing the function takes the address of) and its entries must all land inside the function: every one up
    /// to the bound, or (no compare bounds it) at least two in a row
    fn jump_table(&mut self, r: u64, end: u64, insns: &[Instruction], seed: Option<(Register, u64, u64)>) -> BTreeSet<u64> {
        let mut targets = BTreeSet::new();
        let mut bound: Option<u64> = None;
        let mut load: Option<Instruction> = None;
        for ins in insns {
            let m = mn(ins);
            let k = if m == "JMP" { 0 } else { 1 };
            if (m == "MOV" || m == "MOVSXD" || m == "JMP") && ins.op_count() > k && ins.op_kind(k) == OpKind::Memory
                && ins.memory_index() != Register::None && ins.memory_index_scale() == 4 {
                load = Some(*ins);
            }
        }
        let mut alias = HashSet::new();
        if let Some(l) = load {
            if let Some(ri) = reg_info(l.memory_index()) {
                alias.insert(ri.1);
            }
        }
        for ins in insns.iter().rev() {
            if let Some(l) = load {
                if ins.ip() >= l.ip() {
                    continue;
                }
            }
            let m = mn(ins);
            if (m == "MOV" || m == "MOVZX" || m == "MOVSXD") && ins.op_count() == 2 && ins.op_kind(0) == OpKind::Register
                && reg_info(ins.op_register(0)).map_or(false, |x| alias.contains(&x.1)) {
                if ins.op_kind(1) == OpKind::Register && reg_info(ins.op_register(1)).is_some() {
                    alias.insert(reg_info(ins.op_register(1)).unwrap().1);
                } else if ins.op_kind(1) == OpKind::Memory && reg_info(ins.memory_index()).is_some() {
                    alias.insert(reg_info(ins.memory_index()).unwrap().1);
                }
            } else if m == "CMP" && ins.op_count() == 2 && ins.op_kind(0) == OpKind::Register && crate::func::is_imm(ins.op_kind(1))
                && reg_info(ins.op_register(0)).map_or(false, |x| alias.contains(&x.1)) {
                let v = ins.immediate(1);
                if v < 4096 {
                    bound = Some(v + 1);
                }
                break;
            }
        }
        let img = self.m.img;
        if let Some(b) = bound {
            for ins in insns.iter().rev() {
                // a byte map into the table: addressed absolutely (32-bit) or off the image-base register the table
                // load uses (64-bit); a byte read through any other pointer ([rbx+rdi+20h]) is the switch value itself
                let same_base = ins.memory_base() == Register::None || load.map_or(false, |l| l.memory_base() == ins.memory_base())
                    || std::env::var_os("UEW_LIFT2").is_none() || std::env::var_os("UEW_JT_ANYBASE").is_some();   // the new rule only with UEW_LIFT2=1
                if mn(ins) == "MOVZX" && ins.op_kind(1) == OpKind::Memory && ins.memory_size().size() == 1
                    && ins.memory_index() != Register::None && ins.memory_index_scale() == 1 && same_base {
                    let bt = ((ins.memory_displacement64() & 0xFFFFFFFF) as i64) - if self.m.bits == 32 { self.m.base as i64 } else { 0 };
                    if 0 < bt && (bt as u64 + b) as usize <= img.len() {
                        let s = bt as usize;
                        bound = Some(*img[s..s + b as usize].iter().max().unwrap() as u64 + 1);
                    }
                    break;
                }
            }
        }
        if self.m.bits == 32 {
            for ins in insns {
                let m = mn(ins);
                let k = if m == "JMP" { 0 } else { 1 };
                if !(m == "JMP" || m == "MOV") || ins.op_count() <= k || ins.op_kind(k) != OpKind::Memory
                    || ins.memory_index() == Register::None || ins.memory_index_scale() != 4 || ins.memory_base() != Register::None {
                    continue;
                }
                let tbl = (ins.memory_displacement64() & 0xFFFFFFFF) as i64 - self.m.base as i64;
                if !(0 < tbl && (tbl as u64) < self.m.image_size) {
                    continue;
                }
                if !self.relocset.is_empty() && bound.is_none() {
                    // with relocations the entries are exactly the relocated slots: forwards from the base, and
                    // backwards too (memmove indexes with a negated count); an unused first slot may overlap code
                    let tb = tbl as u64;
                    let ok = |p: u64| self.relocset.contains(&p) && (p as usize) + 4 <= img.len() && self.in_code(self.u32_at(p as usize) as u64);
                    let mut p = tb;
                    if !ok(p) { p += 4; }
                    while ok(p) && p < tb + 4096 { targets.insert(self.u32_at(p as usize) as u64); p += 4; }
                    let mut p = tb.wrapping_sub(4);
                    while p < tb && tb - p <= 4096 && ok(p) { targets.insert(self.u32_at(p as usize) as u64); p = p.wrapping_sub(4); }
                    continue;
                }
                for n in 0..bound.unwrap_or(1024) {
                    let p = tbl as usize + 4 * n as usize;
                    if p + 4 > img.len() {
                        break;
                    }
                    let t = self.u32_at(p) as u64;
                    if !self.in_code(t) {
                        break;
                    }
                    targets.insert(t);
                }
            }
            return targets;
        }
        for ins in insns {
            let m = mn(ins);
            if (m == "MOV" || m == "MOVSXD") && ins.op_count() == 2 && ins.op_kind(1) == OpKind::Memory
                && ins.memory_index() != Register::None && ins.memory_index_scale() == 4 && ins.memory_size().size() == 4 {
                let tbl = ins.memory_displacement64() & 0xFFFFFFFF;
                if !(0 < tbl && tbl < self.m.image_size) {
                    continue;
                }
                for k in 0..bound.unwrap_or(4096) {
                    let p = (tbl + 4 * k) as usize;
                    if p + 4 > img.len() {
                        break;
                    }
                    let t = self.m.base + self.u32_at(p) as u64;
                    if bound.is_some() {
                        if !self.in_code(t) {
                            break;
                        }
                    } else if !(r <= t && t < end) && (self.fam(t).is_none() || self.fam(t) != self.fam(r)) {
                        break;
                    }
                    targets.insert(t);
                }
            }
        }
        let mut lea: HashMap<Register, u64> = HashMap::new();
        if let Some((b, v, _)) = seed {
            lea.insert(b, v);
        }
        for ins in insns {
            let m = mn(ins);
            if m == "LEA" && ins.is_ip_rel_memory_operand() {
                lea.insert(ins.op_register(0), ins.ip_rel_memory_address());
            } else if m == "MOVSXD" && ins.op_kind(1) == OpKind::Memory && lea.contains_key(&ins.memory_base())
                && ins.memory_index_scale() == 4 && ins.memory_displacement64() == 0 {
                let tbl = lea[&ins.memory_base()];
                let mut found = BTreeSet::new();
                let mut whole = true;
                for k in 0..bound.unwrap_or(4096) {
                    let p = tbl as i64 - self.m.base as i64 + 4 * k as i64;
                    if !(0 <= p && (p + 4) as usize <= img.len()) || seed.map_or(false, |s| tbl + 4 * k + 4 > s.2) {
                        whole = false;
                        break;
                    }
                    let d = self.u32_at(p as usize) as i32 as i64;
                    let t = (tbl as i64 + d) as u64;
                    let inside = (r <= t && t < end) || (self.fam(t).is_some() && self.fam(t) == self.fam(r));
                    if !self.in_code(t) || ((bound.is_none() || seed.is_some()) && !inside) {
                        whole = false;
                        break;
                    }
                    found.insert(t);
                }
                if seed.is_some() {
                    // the caller decides whether the seeded base is the table (and records it then)
                    if if bound.is_some() { whole } else { found.len() >= 2 } {
                        targets.extend(found);
                    }
                    continue;
                }
                if !found.is_empty() {
                    self.jt_bases.insert(tbl);
                }
                targets.extend(found);
            }
        }
        targets
    }

    /// clang/rustc relative switch whose table base was loaded long before the dispatch (ahead of a loop, say) and so
    /// lies outside the window: movsxd rX, [rB + idx*4]; add rX, rB; jmp rX (other code may sit between them). Returns
    /// rB when the window ends in that shape and nothing in it writes rB, or rX between the load and the jump
    fn far_table_reg(insns: &[Instruction]) -> Option<Register> {
        let mut info = InstructionInfoFactory::new();
        let mut writes = |ins: &Instruction, r: Register| info.info(ins).used_registers().iter().any(|u| {
            u.register().full_register() == r
                && matches!(u.access(), OpAccess::Write | OpAccess::CondWrite | OpAccess::ReadWrite | OpAccess::ReadCondWrite)
        });
        let (j, rest) = insns.split_last()?;
        if j.op_count() != 1 || j.op0_kind() != OpKind::Register || reg_info(j.op0_register()).map_or(true, |i| i.0 != 'g' || i.2 != 8) {
            return None;
        }
        let x = j.op0_register();
        // back from the jump: add rX, rB, then the load
        let mut i = rest.len();
        let mut b = Register::None;
        while i > 0 {
            i -= 1;
            let ins = &rest[i];
            if b == Register::None {
                if mn(ins) == "ADD" && ins.op_count() == 2 && ins.op0_kind() == OpKind::Register && ins.op0_register() == x
                    && ins.op1_kind() == OpKind::Register && reg_info(ins.op1_register()).map_or(false, |r| r.0 == 'g' && r.2 == 8)
                    && ins.op1_register() != x {
                    b = ins.op1_register();
                } else if writes(ins, x) {
                    return None;
                }
            } else if mn(ins) == "MOVSXD" && ins.op0_kind() == OpKind::Register && ins.op0_register() == x
                && ins.op1_kind() == OpKind::Memory && ins.memory_base() == b && ins.memory_index() != Register::None
                && ins.memory_index_scale() == 4 && ins.memory_displacement64() == 0 {
                // the base register is not set anywhere in the window ahead of the load
                return if rest[..i].iter().any(|p| writes(p, b)) { None } else { Some(b) };
            } else if writes(ins, x) || writes(ins, b) {
                return None;
            }
        }
        None
    }

    fn own(&self, r: u64, t: u64, end: u64) -> bool {
        let inside = (r <= t && t < end) || (self.fam(t).is_some() && self.fam(t) == self.fam(r));
        inside && (t == r || !self.roots.contains(&t))
    }

    fn scan(&mut self, cache: &mut HashMap<u64, Instruction>, r: u64) -> (BTreeSet<u64>, BTreeSet<u64>) {
        let end = self.region_end(r);
        let mut labels = BTreeSet::new();
        labels.insert(r);
        let mut work = vec![r];
        let mut done = HashSet::new();
        let mut extra = BTreeSet::new();
        // rip-relative lea targets in code: function pointers, unless one turns out to be a jump table's base
        let mut lea_ptrs = BTreeSet::new();
        // every rip-relative lea in the function: (register, target)
        let mut leas: BTreeSet<(Register, u64)> = BTreeSet::new();
        // indirect jumps whose table base register is set outside the window: (jmp, window, base register)
        let mut far: Vec<(Instruction, Vec<Instruction>, Register)> = vec![];
        loop {
            while let Some(mut a) = work.pop() {
                while !done.contains(&a) {
                    if a != r && self.roots.contains(&a) {
                        extra.insert(a);
                        break;
                    }
                    done.insert(a);
                    let ins = self.decode(cache, a);
                    if ins.code() == Code::INVALID {
                        break;
                    }
                    let fc = ins.flow_control();
                    let nxt = ins.next_ip();
                    let m = mn(&ins);
                    if fc == FlowControl::ConditionalBranch {
                        let t = ins.near_branch_target();
                        if self.own(r, t, end) {
                            labels.insert(t);
                            work.push(t);
                        } else {
                            extra.insert(t);
                        }
                        if nxt == r || !self.roots.contains(&nxt) {
                            labels.insert(nxt);
                        }
                    } else if fc == FlowControl::UnconditionalBranch {
                        let t = ins.near_branch_target();
                        if self.own(r, t, end) {
                            labels.insert(t);
                            work.push(t);
                        } else if self.in_code(t) {
                            extra.insert(t);
                        }
                        break;
                    } else if fc == FlowControl::IndirectBranch {
                        let w = self.window(&ins);
                        let tbl = self.jump_table(r, end, &w, None);
                        if tbl.is_empty() && self.m.bits == 64 {
                            if let Some(b) = Self::far_table_reg(&w) {
                                far.push((ins, w, b));
                            }
                        }
                        if !tbl.is_empty() {
                            self.jt.insert(ins.ip(), tbl.iter().copied().collect());
                        }
                        for t in tbl {
                            if self.own(r, t, end) {
                                labels.insert(t);
                                work.push(t);
                            } else {
                                extra.insert(t);
                            }
                        }
                        break;
                    } else if fc == FlowControl::Call {
                        let t = ins.near_branch_target();
                        if self.in_code(t) {
                            extra.insert(t);
                        }
                    } else if fc == FlowControl::Return || fc == FlowControl::Exception || m == "INT3" || m == "UD2" || m == "HLT" {
                        break;
                    } else if fc == FlowControl::Interrupt {
                        break;
                    }
                    if m == "LEA" && ins.is_ip_rel_memory_operand() {
                        leas.insert((ins.op0_register(), ins.ip_rel_memory_address()));
                        if self.in_code(ins.ip_rel_memory_address()) {
                            lea_ptrs.insert(ins.ip_rel_memory_address());
                        }
                    }
                    if self.m.bits == 32 {
                        for i in 0..ins.op_count() {
                            let k = ins.op_kind(i);
                            if k == OpKind::Immediate32 || k == OpKind::Immediate8to32 {
                                let v = ins.immediate(i) & 0xFFFFFFFF;
                                if self.in_code(v) {
                                    extra.insert(v);
                                }
                            }
                        }
                    }
                    a = nxt;
                }
            }
            // with everything reachable scanned: the far table's base is the one rip-relative lea of rB in the function
            // whose target reads as a table for this jump (data, not code the scan decoded, with entries landing inside
            // the function); none or several and the jump stays unresolved. A wrong guess costs little: the switch
            // compares the computed target and falls back to rt_jump_fn
            far.sort_by_key(|f| f.0.ip());
            let mut grew = false;
            let mut left = vec![];
            for (j, w, b) in std::mem::take(&mut far) {
                let vals: Vec<u64> = leas.iter().filter(|l| l.0 == b && !done.contains(&l.1)).map(|l| l.1).collect();
                let mut fits = vec![];
                for v in vals {
                    let mut limit = leas.iter().map(|l| l.1).filter(|&x| x > v).min().unwrap_or(u64::MAX);
                    if v < end {
                        limit = limit.min(end);
                    }
                    let t = self.jump_table(r, end, &w, Some((b, v, limit)));
                    if !t.is_empty() {
                        fits.push((v, t));
                    }
                }
                if fits.len() != 1 {
                    left.push((j, w, b));
                    continue;
                }
                let (base, tbl) = fits.pop().unwrap();
                self.jt_bases.insert(base);
                self.jt.insert(j.ip(), tbl.iter().copied().collect());
                for t in tbl {
                    if self.own(r, t, end) {
                        labels.insert(t);
                        if !done.contains(&t) {
                            work.push(t);
                            grew = true;
                        }
                    } else {
                        extra.insert(t);
                    }
                }
            }
            far = left;
            if !grew {
                break;
            }
        }
        for t in lea_ptrs {
            if !self.jt_bases.contains(&t) {
                extra.insert(t);
            }
        }
        self.ends.entry(r).or_insert(end);
        let _ = Mnemonic::INVALID;
        (labels, extra)
    }
}
