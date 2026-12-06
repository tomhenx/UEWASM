//! 64-bit MSVC exception handling, found statically so the lifted code can resume at a catch or an __except block.
//! Windows unwinds x64 frames from .pdata; the runtime does the same (RaiseException and RtlUnwindEx in runtime/rt.c)
//! and calls the CRT's own frame handlers, which are lifted like the rest of the module. A catch ends with RtlUnwindEx
//! restoring the catching function's frame at a continuation address. The lifter gives every function that holds a
//! continuation a host setjmp on entry (rt_eh_slot64) and lifts each continuation as an entry point, as eh32 does.
//! The continuations come from the handler data: FH3 FuncInfo and FH4 FuncInfo4 (the handler map lists them, or the
//! catch funclet returns one with `lea rax, [continuation]`) and __C_specific_handler scope tables (the __except target).
//! analyze() returns {function start: function end} and the continuations, as absolute addresses.
use std::collections::{BTreeMap, BTreeSet};

struct Img<'a> {
    img: &'a [u8],
    funcs: Vec<(u32, u32)>,
}

impl Img<'_> {
    fn u32(&self, r: u32) -> Option<u32> {
        self.img.get(r as usize..r as usize + 4).map(|b| u32::from_le_bytes(b.try_into().unwrap()))
    }
    fn u8(&self, r: u32) -> Option<u8> {
        self.img.get(r as usize).copied()
    }
    /// the .pdata function holding an address
    fn owner(&self, r: u32) -> Option<(u32, u32)> {
        let i = self.funcs.partition_point(|f| f.0 <= r);
        let f = *self.funcs.get(i.checked_sub(1)?)?;
        (r < f.1).then_some(f)
    }
    fn is_start(&self, r: u32) -> bool {
        self.owner(r).is_some_and(|f| f.0 == r)
    }
    /// FH4's compressed unsigned: the low bits of the first byte give the length, the value sits in the top bits of
    /// the little-endian word that ends at the last byte
    fn read_u(&self, p: &mut u32) -> Option<u32> {
        const LEN: [u32; 16] = [1, 2, 1, 3, 1, 2, 1, 4, 1, 2, 1, 3, 1, 2, 1, 5];
        const SHIFT: [u32; 16] = [25, 18, 25, 11, 25, 18, 25, 4, 25, 18, 25, 11, 25, 18, 25, 0];
        let k = (self.u8(*p)? & 15) as usize;
        let end = *p + LEN[k];
        let w = self.u32(end.checked_sub(4)?)?;
        *p = end;
        Some(w >> SHIFT[k])
    }
    fn read_i(&self, p: &mut u32) -> Option<u32> {
        let v = self.u32(*p)?;
        *p += 4;
        Some(v)
    }
    /// what a catch funclet returns: `lea rax, [rip + continuation]` before its `ret`
    fn funclet_conts(&self, funclet: u32, out: &mut Vec<u32>) {
        let Some((_, end)) = self.owner(funclet) else { return };
        let mut k = funclet;
        while k + 7 <= end {
            if self.u8(k) == Some(0x48) && self.u8(k + 1) == Some(0x8D) && self.u8(k + 2) == Some(0x05) {
                let t = (k + 7).wrapping_add(self.u32(k + 3).unwrap_or(0));
                if self.owner(t).is_some() {
                    out.push(t);
                }
            }
            k += 1;
        }
    }

    fn fh3(&self, fi: u32, out: &mut Vec<u32>) -> Option<()> {
        let (ntry, tbm) = (self.u32(fi + 12)?, self.u32(fi + 16)?);
        if ntry > 100_000 {
            return None;
        }
        for i in 0..ntry {
            let e = tbm + 20 * i;
            let (n, ha) = (self.u32(e + 12)?, self.u32(e + 16)?);
            if n > 1000 {
                return None;
            }
            for j in 0..n {
                let f = self.u32(ha + 20 * j + 12)?;
                if !self.is_start(f) {
                    return None;
                }
                self.funclet_conts(f, out);
            }
        }
        Some(())
    }

    fn fh4(&self, fi: u32, begin: u32, out: &mut Vec<u32>) -> Option<()> {
        let mut p = fi;
        let h = self.u8(p)?;
        p += 1;
        if h & 0x80 != 0 {
            return None;
        }
        if h & 0x04 != 0 {
            self.read_u(&mut p)?;
        }
        if h & 0x08 != 0 {
            self.read_i(&mut p)?;
        }
        if h & 0x10 == 0 {
            return Some(());
        }
        let mut q = self.read_i(&mut p)?;
        let ntry = self.read_u(&mut q)?;
        if ntry > 100_000 {
            return None;
        }
        for _ in 0..ntry {
            self.read_u(&mut q)?;
            self.read_u(&mut q)?;
            self.read_u(&mut q)?;
            let mut r = self.read_i(&mut q)?;
            let nh = self.read_u(&mut r)?;
            if nh > 1000 {
                return None;
            }
            for _ in 0..nh {
                let hh = self.u8(r)?;
                r += 1;
                if hh & 0xC0 != 0 || (hh >> 4) & 3 == 3 {
                    return None;
                }
                if hh & 1 != 0 {
                    self.read_u(&mut r)?;
                }
                if hh & 2 != 0 {
                    self.read_i(&mut r)?;
                }
                if hh & 4 != 0 {
                    self.read_u(&mut r)?;
                }
                let f = self.read_i(&mut r)?;
                if !self.is_start(f) {
                    return None;
                }
                let nc = (hh >> 4) & 3;
                if nc == 0 {
                    self.funclet_conts(f, out);
                }
                for _ in 0..nc {
                    let t = if hh & 8 != 0 { self.read_i(&mut r)? } else { begin + self.read_u(&mut r)? };
                    if self.owner(t).is_none() {
                        return None;
                    }
                    out.push(t);
                }
            }
        }
        Some(())
    }

    /// __C_specific_handler: count, then { begin, end, handler or filter, jump target } per scope
    fn seh(&self, hd: u32, begin: u32, end: u32, out: &mut Vec<u32>) -> Option<()> {
        let n = self.u32(hd)?;
        if n == 0 || n > 512 {
            return None;
        }
        for i in 0..n {
            let r = hd + 4 + 16 * i;
            let (b, e, jt) = (self.u32(r)?, self.u32(r + 4)?, self.u32(r + 12)?);
            if b < begin || e > end || b >= e {
                return None;
            }
            if jt != 0 {
                if self.owner(jt).is_none() {
                    return None;
                }
                out.push(jt);
            }
        }
        Some(())
    }
}

pub fn analyze(img: &[u8], base: u64, functions: &[(u32, u32)], unwind: &BTreeMap<u32, u32>) -> (BTreeMap<u64, u64>, BTreeSet<u64>) {
    let mut funcs = functions.to_vec();
    funcs.sort();
    let im = Img { img, funcs };
    let mut conts = BTreeSet::new();
    let mut done = BTreeSet::new();
    for &(b, e) in &im.funcs {
        let Some(&u) = unwind.get(&b) else { continue };
        if u & 1 != 0 {
            continue;
        }
        let Some(vf) = im.u8(u) else { continue };
        let flags = vf >> 3;
        // a handler of its own (exception or termination), not a chained part of another function
        if flags & 3 == 0 || flags & 4 != 0 {
            continue;
        }
        let cnt = im.u8(u + 2).unwrap_or(0) as u32;
        let hd = u + 4 + 4 + 2 * ((cnt + 1) & !1);
        let Some(d0) = im.u32(hd) else { continue };
        let mut found = Vec::new();
        let magic = if d0 >= 0x1000 { im.u32(d0) } else { None };
        let ok = if magic.is_some_and(|m| (0x1993_0520..=0x1993_0522).contains(&m)) {
            !done.insert(d0) || im.fh3(d0, &mut found).is_some()
        } else if d0 < 0x1000 {
            im.seh(hd, b, e, &mut found).is_some()
        } else if (d0 as usize) < img.len() && !im.owner(d0).is_some() {
            im.fh4(d0, b, &mut found).is_some()
        } else {
            false
        };
        if ok {
            conts.extend(found);
        }
    }
    let mut starts = BTreeMap::new();
    for &t in &conts {
        if let Some((fb, fe)) = im.owner(t) {
            starts.insert(base + fb as u64, base + fe as u64);
        }
    }
    (starts, conts.into_iter().map(|t| base + t as u64).collect())
}
