"""Generate C for a whole NSO module.

Usage: gen.py <name> <nso> <base> <outdir> [--hle hle_symbols.txt] [--chunk N] [--simd asm|c] [--sites manifest.json]
        [--hle-funcs hle_funcs.txt]

--simd: FP/SIMD/CRC32 as AArch64 inline asm (default on arm64 hosts) or portable C (default elsewhere).

--sites: the live sites a code mod writes into this module (data/mods/smoo-plus/<release>.json; docs/smoo-plus.md):
the module's entries in the manifest's "sites", checked in the generated code against the word the game code
has there. Without it the output is exactly what it was.

--hle-funcs: the runtime's HLE_FUNC names, one per line (tools/hle_funcs.py writes the packages' gamelib-src/hle_funcs.txt;
a checkout has runtime/ next to tools/ and needs no file). A code mod's sdk gets those bodies from the runtime
(runtime/hle/hle.h), which it finds itself; without the names next to a packaged generator it used to get none.
"""
import argparse
import bisect
import hashlib
import json
import os
import platform
import re
import struct
import sys
import time
from collections import Counter

import unicorn as uc
from unicorn import arm64_const as A

from analyze import eh_frame_functions
from hle_funcs import hle_func_names, mod_call_names, read_names as read_hle_funcs
from lifter import Insn, Lifter, Unsupported, bits, emit_asm_batch, hx, sext
from nso import Nso, R_AARCH64_RELATIVE

SCRATCH_MEM = 0x7300000000

def sext26(w):
    v = w & 0x03FFFFFF
    return v - 0x04000000 if v & 0x02000000 else v


def fname(a):
    return f'f_{a:x}'


def sitelabel(a):
    """A mid site's label, L_site_<address> (not L_<address>, which the lifted code's own labels use)."""
    return f'L_site_{a:x}'


def sanitize(sym):
    return 'hle_' + re.sub(r'[^A-Za-z0-9_]', '_', sym)


class Module:
    def __init__(self, name, path, base, simd='asm'):
        self.name = name
        self.nso = Nso(path)
        self.base = base
        n = self.nso
        self.lo = base + n.text[0]
        self.hi = base + n.text[0] + n.text[1]
        self.words = struct.unpack(f'<{n.text[1] // 4}I', bytes(n.image[n.text[0]:n.text[0] + n.text[1]]))
        self.lifter = Lifter(base, simd)
        # (tools/odyssey_patches.py: by address, for Odyssey's main in the builds it knows (1.0.0, 1.4.1) - other modules
        # are lifted unpatched)
        # (clang/LLD builds may leave the build id all zeros: the embedded SDK version (~0x130000) then says who it is)
        self.build = n.build_id[:16] or f'sdk{n.sdk_version:x}'
        # The module file's sha256: a code mod's module is identified by this, not by the embedded SDK version its build
        # name is (two clang builds with the same SDK version are not one binary: tools/odyssey_patches.py
        # ORIGINAL_WRAPPERS_REL_BY_BUILD, 'sha256:<the first 8 hex digits>').
        with open(path, 'rb') as f:
            self.sha256 = hashlib.sha256(f.read()).hexdigest()
        # (authored at 0x7000000000, as on the console: rebased to this module's base, e.g. PS5's 0x1000000000)
        self.patches = rebase_patches(self.build, base)
        self.original_wrappers = rebase_original_wrappers(self.build, base)
        print(f'{name}: build {self.build}, Odyssey patches {"on" if self.patches else "off"}', file=sys.stderr)
        self.cache = {}
        self.stats = Counter()
        self.mu = None
        self.sites = None  # Sites (--sites): the code mod's live sites in this module
        self.mid_sites = {}  # (its mid sites, for scan)
        self.br_all = False  # (--br-all)
        self.hle_dyn = {}    # (a code mod's sdk: address -> the HLE_FUNC name its body calls)

    def in_text(self, a):
        return self.lo <= a < self.hi and a % 4 == 0

    def word(self, a):
        return self.words[(a - self.lo) // 4]

    def direct(self, a):
        """Whether a direct b/bl to a may call the lifted function there. Not in a code mod's module (--br-all) when the
        image has a zero word there: that is a LibHakkun trampoline backup (SMOO-Plus SR-1.0.0, LibHakkun 6c232a22: a
        static 5-word block in .text.trampolines_static whose address the mod's code knows, so clang emits `bl backup`
        to call a hook's original). LibHakkun writes the block at run time; the lifted copy is the image's zeros (a trap).
        Such a call goes through rt_dispatch, whose resolver (runtime/dispatch.c rt_tramp_lookup) runs the hooked
        function's lifted original. Vanilla modules are never --br-all, so their code doesn't change."""
        return self.in_text(a) and not (self.br_all and self.word(a) == 0)

    def lift(self, a):
        ins = self.cache.get(a)
        if ins is None:
            try:
                ins = self.lifter.lift(self.word(a), a)
            except Unsupported as e:
                self.stats['unsupported'] += 1
                ins = Insn('trap', f'rt_udf(c, {hx(a)}); /* {e} */')
            self.cache[a] = ins
        return ins

    def boundaries(self):
        n, b = self.nso, self.base
        starts = set()
        for a in eh_frame_functions(n):
            starts.add(b + a)
        for name, info, shndx, value, size in n.syms:
            if shndx and (info & 0xF) == 2:
                starts.add(b + value)
        for off, typ, sym, add in n.relocs:
            if typ == R_AARCH64_RELATIVE:
                starts.add(b + add)
        starts = sorted(a for a in starts if self.in_text(a))
        return starts

    def symbol(self, name):
        """The module offset of a defined symbol in the NSO's own table (the manifest's mangled names; the lowest of
        several), or None. Its section isn't checked: in_text does that for the site's address."""
        if getattr(self, '_symbols', None) is None:
            self._symbols = {}
            for n, info, shndx, value, size in self.nso.syms:
                if shndx and n:
                    self._symbols.setdefault(n, set()).add(value)
        vals = self._symbols.get(name)
        return min(vals) if vals else None

    # ------------------------------------------------------------ jump tables

    def emu(self):
        if self.mu is None:
            mu = uc.Uc(uc.UC_ARCH_ARM64, uc.UC_MODE_ARM)
            n = self.nso
            mu.mem_map(self.base, len(n.image))
            mu.mem_write(self.base, bytes(n.image))
            mu.mem_map(SCRATCH_MEM, 0x100000)
            mu.reg_write(A.UC_ARM64_REG_CPACR_EL1, 0x300000)
            self.mu = mu
        return self.mu

    def jump_table(self, br_pc, entry, end):
        """Resolve `br xN` targets from a bounds-checked jump table, or None."""
        r = self._jump_table_fallthrough(br_pc, entry, end)
        if r is None:
            r = self._jump_table_taken(br_pc, entry, end)
        return r

    def _index_regs(self, start, at, idx):
        """The index register plus registers holding the same value in start..at: sources it was
        copied/masked from, and copies of those (the table lookup sometimes recomputes the index
        from another copy after the bounds check)."""
        def copy_src(w):
            if (w & 0x7F800000) == 0x12000000:  # AND (imm)
                return bits(w, 5, 5)
            if (w & 0x7FE0FFE0) == 0x2A0003E0:  # MOV (ORR with zr)
                return bits(w, 16, 5)
            if (w & 0x7F800000) in (0x53000000, 0x13000000):  # UBFM/SBFM (uxtb, uxth, sxtw...)
                return bits(w, 5, 5)
            return None
        regs = {idx}
        changed = True
        while changed:
            changed = False
            for a in range(start, at, 4):
                w = self.word(a)
                rd, src = w & 31, copy_src(w)
                if src is None or src >= 31 or rd >= 31:
                    continue
                for x, y in ((rd, src), (src, rd)):
                    if x in regs and y not in regs:
                        regs.add(y)
                        changed = True
        return sorted(regs)

    def _set_index(self, mu, regs, i):
        for r in regs:
            mu.reg_write(A.UC_ARM64_REG_X0 + r if r < 29 else A.UC_ARM64_REG_X29, i)

    def hook_before(self, a):
        """True when a code mod's mid site (--sites) sits at `a`: the lifted code at it can do anything, so patterns
        looking for instructions next to `a` stop there."""
        return a in self.mid_sites

    def _emulate_table(self, br_pc, entry, end, start, idx, count, set_at):
        """Run start..br for each index value (set at address set_at), collect targets."""
        if any(self.hook_before(a) for a in range(start, br_pc, 4)):
            return None
        mu = self.emu()
        rn = bits(self.word(br_pc), 5, 5)

        def step_to(frm, to):
            pc = frm
            for _ in range(64):
                if pc == to:
                    return True
                if self.hook_before(pc):
                    return False
                mu.emu_start(pc, 0, count=1)
                pc = mu.reg_read(A.UC_ARM64_REG_PC)
            return False

        targets = []
        try:
            for i in range(count):
                for r in range(29):
                    mu.reg_write(A.UC_ARM64_REG_X0 + r, SCRATCH_MEM + 0x80000)
                mu.reg_write(A.UC_ARM64_REG_SP, SCRATCH_MEM + 0x80000)
                a2 = entry
                while a2 < start:
                    w2 = self.word(a2)
                    if (w2 & 0x1F000000) == 0x10000000 or (w2 & 0xFF800000) == 0x91000000:
                        mu.emu_start(a2, 0, count=1)
                    a2 += 4
                if set_at != start and not step_to(start, set_at):
                    return None
                self._set_index(mu, [idx], i)
                if not step_to(set_at, br_pc):
                    return None
                t = mu.reg_read(A.UC_ARM64_REG_X0 + rn if rn < 29 else
                                (A.UC_ARM64_REG_X29 if rn == 29 else A.UC_ARM64_REG_X30))
                if not (entry <= t < end) or t % 4:
                    return None
                targets.append(t)
        except uc.UcError:
            return None
        return sorted(set(targets))

    def _jump_table_taken(self, br_pc, entry, end):
        """Form: cmp idx, #N ; b.ls/b.lo table ... table: <address math> ; br"""
        # start of the block holding the br
        s = br_pc
        while (s - 4 >= entry and br_pc - (s - 4) <= 4 * 12 and self.lift(s - 4).kind in ('op', 'asm')
               and not self.hook_before(s - 4)):
            s -= 4
        for g in range(entry, end, 4):
            w = self.word(g)
            if (w & 0xFF000010) != 0x54000000 or bits(w, 0, 4) not in (9, 3):
                continue
            t = g + sext(bits(w, 5, 19), 19) * 4
            if t != s or self.hook_before(g - 4):
                continue
            cw = self.word(g - 4) if g - 4 >= entry else 0
            if (cw & 0x7F80001F) != 0x7100001F or bits(cw, 22, 1):
                continue
            limit = bits(cw, 10, 12)
            count = limit + 1 if bits(w, 0, 4) == 9 else limit
            if count <= 0 or count > 4096:
                continue
            return self._emulate_table(br_pc, entry, end, s, bits(cw, 5, 5), count, s)
        return None

    def _jump_table_fallthrough(self, br_pc, entry, end):
        rn = bits(self.word(br_pc), 5, 5)
        # find the guarding b.hi / b.hs and its cmp, scanning backwards
        a = br_pc - 4
        guard = cmp = None
        while a >= entry and br_pc - a <= 4 * 16 and not self.hook_before(a):
            w = self.word(a)
            if (w & 0xFF000010) == 0x54000000 and bits(w, 0, 4) in (8, 2):
                guard = a
                break
            if self.lift(a).kind in ('b', 'bl', 'blr', 'br', 'ret', 'trap'):
                return None
            a -= 4
        if guard is None:
            return None
        a = guard - 4
        while a >= entry and guard - a <= 4 * 8 and not self.hook_before(a):
            w = self.word(a)
            # SUBS (imm) with Rd = zr, i.e. CMP #imm
            if (w & 0x7F80001F) == 0x7100001F:
                cmp = a
                break
            if self.lift(a).kind != 'op':
                return None
            a -= 4
        if cmp is None:
            return None
        w = self.word(cmp)
        if bits(w, 22, 1):
            return None
        limit = bits(w, 10, 12)
        count = limit + 1 if bits(self.word(guard), 0, 4) == 8 else limit
        if count <= 0 or count > 4096:
            return None
        idx = bits(w, 5, 5)
        # window start: back from cmp to the first control-flow instruction
        start = cmp
        while (start - 4 >= entry and cmp - (start - 4) <= 4 * 12 and self.lift(start - 4).kind in ('op', 'asm')
               and not self.hook_before(start - 4)):
            start -= 4
        idx_regs = self._index_regs(start, cmp, idx)
        mu = self.emu()
        targets = []

        def step_to(frm, to):
            # single-step: Unicorn's `until` is unreliable mid translation-block
            pc = frm
            for _ in range(64):
                if pc == to:
                    return True
                mu.emu_start(pc, 0, count=1)
                pc = mu.reg_read(A.UC_ARM64_REG_PC)
            return False

        try:
            # Replay address materialization (ADRP/ADR/ADD-imm) and step start->cmp ONCE, then snapshot GP
            # registers so each switch case only restores the snapshot and steps cmp->br_pc (5-10x faster lifting).
            for r in range(29):
                mu.reg_write(A.UC_ARM64_REG_X0 + r, SCRATCH_MEM + 0x80000)
            mu.reg_write(A.UC_ARM64_REG_SP, SCRATCH_MEM + 0x80000)
            a2 = entry
            while a2 < start:
                w2 = self.word(a2)
                if (w2 & 0x1F000000) == 0x10000000 or (w2 & 0xFF800000) == 0x91000000:
                    mu.emu_start(a2, 0, count=1)
                a2 += 4
            if not step_to(start, cmp):
                return None
            snap_regs = [mu.reg_read(A.UC_ARM64_REG_X0 + r) for r in range(29)]
            snap_x29 = mu.reg_read(A.UC_ARM64_REG_X29)
            snap_x30 = mu.reg_read(A.UC_ARM64_REG_X30)
            snap_sp = mu.reg_read(A.UC_ARM64_REG_SP)
            for i in range(count):
                if i:
                    for r in range(29):
                        mu.reg_write(A.UC_ARM64_REG_X0 + r, snap_regs[r])
                    mu.reg_write(A.UC_ARM64_REG_X29, snap_x29)
                    mu.reg_write(A.UC_ARM64_REG_X30, snap_x30)
                    mu.reg_write(A.UC_ARM64_REG_SP, snap_sp)
                self._set_index(mu, idx_regs, i)
                if not step_to(cmp, br_pc):
                    return None
                t = mu.reg_read(A.UC_ARM64_REG_X0 + rn if rn < 29 else
                                (A.UC_ARM64_REG_X29 if rn == 29 else A.UC_ARM64_REG_X30))
                if not (entry <= t < end) or t % 4:
                    return None
                targets.append(t)
        except uc.UcError:
            return None
        return sorted(set(targets))

    # ------------------------------------------------------------ functions

    def computed_target(self, br_pc, entry):
        """True if the br register comes from address arithmetic (a table) rather than a load."""
        rn = bits(self.word(br_pc), 5, 5)
        a = br_pc - 4
        while a >= entry and br_pc - a <= 4 * 16:
            w = self.word(a)
            if self.lift(a).kind not in ('op', 'asm') or self.hook_before(a):
                return False
            if (w & 31) == rn:
                if (w & 0x1F000000) == 0x0B000000:  # ADD/SUB (shifted or extended register)
                    return True
                if (w & 0x9F000000) == 0x10000000:  # ADR
                    return True
                return False
            a -= 4
        return False

    def scan(self, entry, end):
        """Collect labels and external entries referenced by a function."""
        labels, ext, tables = {entry}, set(), {}
        terminated = False
        # A code mod's mid site from here on (--sites): an entry of its own, so the function has to end before it (it is
        # an instruction that may be replaced, which a lifted instruction's own label could not tell from a jump's)
        stop = min((a for a in self.mid_sites if entry < a < end), default=end)
        for a in range(entry, stop, 4):
            ins = self.lift(a)
            # (a target past a mid site is another front's: the lifted code that jumps there can leave a mid site's C)
            here = (lambda t: entry <= t < stop) if stop < end else (lambda t: entry <= t < end)
            if ins.kind in ('b', 'bcond'):
                t = ins.target
                if here(t):
                    labels.add(t)
                elif self.in_text(t):
                    ext.add(t)
            elif ins.kind == 'bl':
                if self.in_text(ins.target):
                    ext.add(ins.target)
            elif ins.kind == 'br':
                jt = None if self.br_all else self.jump_table(a, entry, end)
                if self.br_all:
                    # (--br-all, a code mod's clang-built module: every br may reach any instruction of its function, and
                    # anything else through rt_dispatch. A table's targets anywhere in the text become entries - clang's
                    # compressed tables jump from an ADR'd base the discovery split off as a function of its own)
                    for t in self.jump_table(a, entry, self.hi) or ():
                        if here(t):
                            labels.add(t)
                        elif self.in_text(t):
                            ext.add(t)
                    tables[a] = 'all'
                    self.stats['br_all_labels'] += 1
                elif jt and not all(here(t) for t in jt):
                    tables[a] = 'all'  # (a target past the mid site: any instruction of this front is a label)
                    self.stats['br_all_labels'] += 1
                elif jt:
                    tables[a] = jt
                    labels.update(jt)
                    self.stats['jumptables'] += 1
                elif self.computed_target(a, entry):
                    # unresolved table jump: allow jumping to any instruction of the function
                    tables[a] = 'all'
                    self.stats['br_all_labels'] += 1
                else:
                    self.stats['br_dispatch'] += 1
            terminated = ins.kind in ('b', 'br', 'ret', 'trap')
        if not terminated and (stop if stop < end else end) < self.hi:
            ext.add(stop if stop < end else end)
        return labels, ext, tables

    def render_single(self, ins, a, jump, refs):
        """C for one lifted instruction (no batching); used for patch variants."""
        k = ins.kind
        if k == 'asm':
            return [emit_asm_batch([ins.asm])]
        if k in ('op', 'trap'):
            return [ins.code]
        if k == 'b':
            return [jump(ins.target)]
        if k == 'bcond':
            return [f'if ({ins.cond}) {{ {jump(ins.target)} }}']
        if k == 'bl':
            t = ins.target
            if self.direct(t):
                refs.add(t)
                return [f'c->x[30] = {hx(a + 4)}; {fname(t)}(c);']
            return [f'c->x[30] = {hx(a + 4)}; c->pc = {hx(t)}; rt_dispatch(c);']
        if k == 'blr':
            return [f'c->pc = {ins.target}; c->x[30] = {hx(a + 4)}; rt_dispatch(c);']
        if k == 'br':
            return [f'c->pc = {ins.target}; __attribute__((musttail)) return rt_dispatch(c);']
        if k == 'ret':
            return ['return;']
        raise Unsupported(k)

    def emit_function(self, entry, end, labels, tables, hle):
        sites = self.sites
        # (a mid site at the entry: it wraps f_X_original too, see Sites.wrap_entry, as the instruction is in the body)
        mid = {a: s for a, s in (sites.mid if sites else {}).items() if entry <= a < end}
        out = [f'void {fname(entry)}(Cpu * __restrict__ c) {{']
        if entry in hle:
            out.append(f'    {sanitize(hle[entry])}(c);')
            out.append('}')
            # (a code mod's entry site on an HLE body: the check wraps the host call - its original - too)
            return sites.wrap_entry(entry, out) if sites and entry in sites.entry else out
        if entry in self.hle_dyn:  # (a code mod's sdk: the runtime's implementation by name, looked up once)
            out.append('    static void (*f)(Cpu *);')
            out.append(f'    if (!f) {{ extern void (*hle_lookup_impl(const char *))(Cpu *); f = hle_lookup_impl("{self.hle_dyn[entry]}"); }}')
            out.append('    f(c);')
            out.append('}')
            return sites.wrap_entry(entry, out) if sites and entry in sites.entry else out
        out.append(f'    FN_ENTER({hx(entry)});')
        batch = []
        refs = set()

        def flush():
            if batch:
                out.append('    ' + emit_asm_batch(batch))
                batch.clear()

        def jump(t):
            if entry <= t < end:
                return f'goto L_{t:x};'
            if not self.direct(t):
                return f'c->pc = {hx(t)}; __attribute__((musttail)) return rt_dispatch(c);'
            refs.add(t)
            return f'__attribute__((musttail)) return {fname(t)}(c);'

        # Only emit labels at every 4-byte instruction when an unresolved 'all' indirect jump requires L_dispatch
        # (resolved jump tables no longer shatter every basic block into 1-instruction blocks).
        all_labels = any(v == 'all' for v in tables.values()) or bool(os.environ.get('ODYSSEY_GEN_ALL_LABELS'))
        if all_labels:
            labels = set(range(entry, end, 4))
        last = None
        for a in range(entry, end, 4):
            ins = self.lift(a)
            if a in labels:
                flush()
                out.append(f'L_{a:x}:;')
            if a in self.patches:  # hand-written replacement for one instruction (tools/odyssey_patches.py)
                flush()
                out.append('    ' + self.patches[a](self, a))
                last = 'op'
                continue
            if a in mid:  # a code mod's site: the live word, then the original or the mod's (docs/smoo-plus.md)
                flush()
                out += sites.mid_check(a, self.render_single(ins, a, jump, refs))
                last = ins.kind
                continue
            k = ins.kind
            if k == 'asm':
                if len(batch) >= 24:
                    flush()
                batch.append(ins.asm)
                try:
                    emit_asm_batch(batch)
                except Unsupported:
                    batch.pop()
                    flush()
                    batch.append(ins.asm)
                last = k
                continue
            flush()
            if k == 'op' or k == 'trap':
                out.append('    ' + ins.code)
            elif k == 'b':
                out.append('    ' + jump(ins.target))
            elif k == 'bcond':
                out.append(f'    if ({ins.cond}) {{ {jump(ins.target)} }}')
            elif k == 'bl':
                t = ins.target
                if self.direct(t):
                    refs.add(t)
                    out.append(f'    c->x[30] = {hx(a + 4)}; {fname(t)}(c);')
                else:
                    out.append(f'    c->x[30] = {hx(a + 4)}; c->pc = {hx(t)}; rt_dispatch(c);')
            elif k == 'blr':
                out.append(f'    c->pc = {ins.target}; c->x[30] = {hx(a + 4)}; rt_dispatch(c);')
            elif k == 'br':
                jt = tables.get(a)
                if jt == 'all':
                    out.append(f'    c->pc = {ins.target}; goto L_dispatch;')
                    continue
                if jt:
                    cases = ' '.join(f'case {hx(t)}: goto L_{t:x};' for t in jt)
                    out.append(f'    switch ({ins.target}) {{ {cases} default: break; }}')
                    if all_labels:
                        out.append(f'    c->pc = {ins.target}; goto L_dispatch;')
                    else:
                        out.append(f'    c->pc = {ins.target}; __attribute__((musttail)) return rt_dispatch(c);')
                    continue
                out.append(f'    c->pc = {ins.target}; __attribute__((musttail)) return rt_dispatch(c);')
            elif k == 'ret':
                out.append('    return;')
            last = k
        flush()
        if last not in ('b', 'br', 'ret', 'trap'):
            out.append('    ' + jump(end) if end < self.hi else f'    rt_udf(c, {hx(end)});')
        if all_labels:
            out.append('L_dispatch:')
            cases = ' '.join(f'case {hx(t)}: goto L_{t:x};' for t in range(entry, end, 4))
            out.append(f'    switch (c->pc) {{ {cases} default: break; }}')
            out.append('    __attribute__((musttail)) return rt_dispatch(c);')
        out.append('}')
        self._refs = refs
        wrapper = (self.original_wrappers.get(entry) or
                   ORIGINAL_WRAPPERS_REL_BY_BUILD.get(f'sha256:{self.sha256[:8]}', {}).get(entry - self.base))
        if wrapper:
            out = wrap_original(entry, out, wrapper)
        if sites and entry in sites.entry:
            # (the check around both: outermost, so a direct call checks the live word first, and a runtime wrapper's
            # original_function is still that body - names unchanged: what the module's sites.c declares is the one body)
            out = sites.wrap_entry(entry, out)
        return out


from odyssey_patches import (ORIGINAL_WRAPPERS_REL_BY_BUILD, rebase_hle, rebase_original_wrappers,
                             rebase_patches)


def wrap_original(entry, body, wrapper):
    """Intercept direct and indirect calls while keeping the original callable."""
    body = list(body)
    original = fname(entry) + '_original'
    body[0] = f'static void {original}(Cpu * __restrict__ c) {{'
    body += [f'void {wrapper}(Cpu *, GuestFn);',
             f'void {fname(entry)}(Cpu *c) {{ {wrapper}(c, {original}); }}']
    return body


# ---------------------------------------------------------------- code mod sites (--sites, docs/smoo-plus.md)
#
# A code mod (SMOO-Plus: a LibHakkun module, guest module subsdk4) writes instruction words into the game's code at run
# time, through an RW alias of its .text: the word really lands in guest memory at the original address. The generated
# code only sees it where a check was compiled, so each of the manifest's sites for this module gets one:
#
#   entry  kind "hook" (trampoline/replace), or a "b" patch at a function's first instruction: the function keeps its
#          lifted body as f_X_original and its entry checks the live word (outermost, around a runtime wrapper too), so
#          direct C calls from the lifted code are covered like the calls through rt_dispatch;
#   mid    anything else (an instruction inside a function): the check sits in emit_function's loop, where that
#          instruction is, and runs what the mod wrote in its place (or nothing, for a nop).
#
# The runtime runs NOP, B/BL, RET, BR, BLR, MOVZ/MOVN/MOVK, ORR-immediate (MOV #imm), FMOV immediates and CMP/CMN
# (runtime/codemod_sites.c). What a site may be written with is the manifest's "writes" (and none outside it); a b/bl
# patch's target is the mod's own code, so its word is the mod's (no "writes": the site prints the word it sees). And
# LibHakkun's trampoline backup is the target's first word copied verbatim: the lifted code runs the original there.

def codemod_decode(w):
    """(kind, what) of a word a site may be written with, or (None, unhandled): what LibHakkun's assembler writes for a
    patch (tools/mod_sites.py: mov is movz or movn, mov to a register is orr with a zero register, nop, b, bl, ret,
    br, blr...) and what runtime/codemod_sites.c runs in place of the lifted instruction."""
    r, sf, hw = w & 31, bits(w, 31, 1), bits(w, 21, 2)
    if w == 0xD503201F:
        return 'nop', 'nop'
    if (w & 0x7C000000) == 0x14000000:
        return 'b', 'b'
    if (w & 0xFC000000) == 0x94000000:
        return 'bl', 'bl'
    if (w & 0xFFFFFC1F) == 0xD65F0000:
        return 'ret', 'ret'
    if (w & 0xFFFFFC1F) == 0xD61F0000:
        return 'br', 'br'
    if (w & 0xFFFFFC1F) == 0xD63F0000:
        return 'blr', 'blr'
    if (w & 0x1F800000) == 0x12800000 and (sf or hw <= 1):  # MOVZ / MOVN / MOVK
        opc, reg = bits(w, 29, 2), ('x' if sf else 'w') + str(r)
        if opc == 0:  # MOVN: the assembler's mov takes the value, which is the complement
            return 'mov', f'mov {reg}, #{(~bits(w, 5, 16) << (hw * 16)) & ((1 << (64 if sf else 32)) - 1):#x} (movn)'
        if opc == 3:
            return 'mov', f'movk {reg}, #{bits(w, 5, 16):#x}' + (f' lsl {hw * 16}' if hw else '')
        return 'mov', f'mov {reg}, #{bits(w, 5, 16) << (hw * 16):#x}'
    if (w & 0x7F800000) == 0x32000000 and r != 31:  # ORR (immediate), a bitmask immediate: MOV #imm (orr d, zr, #imm)
        return 'mov', f'mov {("x" if sf else "w")}{r}, #bitmask (orr, n={bits(w, 22, 1)} immr={bits(w, 16, 6)} imms={bits(w, 10, 6)})'
    if (w & 0x1F000000) == 0x11000000 and bits(w, 29, 2) == 2 and r == 31:  # SUBS/ADDS zr: CMP/CMN #imm
        imm = bits(w, 10, 12) << (12 if bits(w, 22, 1) else 0)
        return 'cmp', f'{"cmn" if bits(w, 30, 1) else "cmp"} {("x" if sf else "w")}{bits(w, 5, 5)}, #{imm:#x}'
    if (w & 0x1F200000) == 0x0B200000 and bits(w, 29, 2) == 2 and r == 31:  # SUBS/ADDS (registers) zr: CMP/CMN reg
        return 'cmp', f'{"cmn" if bits(w, 30, 1) else "cmp"} {("x" if sf else "w")}{bits(w, 5, 5)}, {("x" if sf else "w")}{bits(w, 16, 5)}'
    if w in (0x1E201000, 0x1E601000):  # a scalar FMOV immediate: the manifest names it, the generator leaves it be
        return 'fmov', f'fmov {"d" if w & 0x200000 else "s"}{r}, #imm8 {bits(w, 13, 8):#04x}'
    return None, f'{w:#010x}'


def entry_nonoriginal(entry, orig):
    """The check's taken branch at an entry site: what the lifted code does in place of the mod's word (the word
    read again there, so nothing of it is kept across the branch)."""
    return (f'uint32_t w = *(volatile uint32_t *)(uintptr_t){hx(entry)}; '
            f'if (__builtin_expect(w != {orig:#x}, 0)) {{ codemod_enter(c, {hx(entry)}, w); return; }}')


def mid_nonoriginal(a):
    """The same at a mid site: the word read again there, then the lifted function's next instruction (codemod_exec: 0)."""
    return f'uint32_t w = *(volatile uint32_t *)(uintptr_t){hx(a)}; if (codemod_exec(c, {hx(a)}, w)) return;'


class Sites:
    """This module's sites in a manifest (--sites): their addresses, the words the game code has there, entry or mid."""

    def __init__(self, gen, path):
        self.gen = gen
        self.path = path
        self.mod = None
        self.by_addr = {}   # address -> site (dict of the manifest's entry, addr, name, orig, kind_site)
        self.added = []     # entry sites that were not function starts before (the generator adds them)
        self.errors, self.warnings = [], []  # ((site, why)): errors exit non-zero, warnings are printed
        manifest = {}
        try:
            with open(path) as f:
                manifest = json.load(f)
        except (OSError, ValueError) as e:
            self.errors.append(({'module': gen.name, 'source': path}, f'the manifest: {e}'))
        self.mod = manifest.get('release') or manifest.get('mod')
        for site in manifest.get('sites', []):
            if site.get('module') == gen.name:
                self._resolve(site)
        self._check()
        self.entry = {a: s for a, s in self.by_addr.items() if s['kind_site'] == 'entry'}
        self.mid = {a: s for a, s in self.by_addr.items() if s['kind_site'] == 'mid'}
        gen.mid_sites = self.mid

    def _resolve(self, site):
        gen, t = self.gen, site.get('target') or {}
        if t.get('offset') is not None:
            a, name = gen.lo + t['offset'], f'{gen.name}+{t["offset"]:#x}'
        elif t.get('symbol'):
            if t.get('module') not in (None, gen.name):
                return self.errors.append((site, f'its symbol is in {t["module"]}, not {gen.name}'))
            values = gen.symbol(t['symbol'])
            if values is None:
                return self.errors.append((site, f'no symbol {t["symbol"]} in {gen.name}\'s symbol table'))
            a = gen.base + values + t.get('addend', 0)
            name = t['symbol'] + (f'+{t["addend"]:#x}' if t.get('addend') else '')
        else:
            return self.errors.append((site, 'no symbol and no offset'))
        if not gen.in_text(a):
            return self.errors.append((site, f'{name} -> {a:#x}: not in {gen.name}\'s text ({gen.lo:#x}-{gen.hi:#x})'))
        if a in self.by_addr:
            return self.warnings.append((site, f'{name} -> {a:#x}: {self.by_addr[a]["source"]} lists it too'))
        self.by_addr[a] = dict(site, addr=a, name=name, orig=gen.word(a),
                               kind_site='entry' if site.get('kind') == 'hook' or site.get('write') == 'b' else 'mid')

    def _check(self):
        gen = self.gen
        for a, site in self.by_addr.items():
            w = site['orig']
            if site['kind_site'] == 'entry' and (w & 0x7C000000) != 0x14000000:
                # LibHakkun's backup is the target's first word copied verbatim (not relocated; Trampoline.h) and a B
                # back to X+4: the word runs at the backup's address, so it has to mean the same there (a B's target
                # is relative), or the mod trampoline doesn't come back
                self.warnings.append((site, f'the entry\'s word {w:#x} is not a B: the mod\'s backup copies it verbatim'))
            if site.get('write') in ('b', 'bl'):
                # the mod's own function: its word is the mod's code (an imm26 into subsdk4), nothing to check
                self.warnings.append((site, f'{site["write"]}: the word is the mod\'s code; the site prints what it sees'))
            if site.get('write', '').startswith('insn'):
                for word in site.get('writes', []):
                    w2 = int(word, 0)
                    kind, what = codemod_decode(w2)
                    site.setdefault('decoded', []).append((w2, kind, what))
                    if kind is None:
                        self.warnings.append((site, f'writes {what}: the runtime does not run it (it is printed)'))
            ins = gen.lift(a)
            site['lifted'] = ins.kind
            if site['kind_site'] == 'mid' and ins.kind in ('br', 'blr', 'trap'):
                self.warnings.append((site, f'the lifted instruction is a {ins.kind}: the site falls through it'))

    def report(self, log):
        for site, why in self.errors:
            log(f'{self.gen.name}: SITE ERROR {self._say(site)}: {why}')
        for site, why in self.warnings:
            log(f'{self.gen.name}: site warning {self._say(site)}: {why}')

    def _say(self, site):
        t = site.get('target') or {}
        at = (f'{t["symbol"]}+{t["addend"]:#x}' if t.get('addend') else t['symbol']) if t.get('symbol') \
            else f'{t.get("module")}+{t["offset"]:#x}' if t.get('offset') is not None else '?'
        return f'{at} ({site.get("kind")}, {site.get("source")})'

    # -- what the generator writes
    def wrap_entry(self, entry, body):
        """The function's check around its lifted body (`body`'s first line opens f_X)."""
        orig = self.entry[entry]['orig']
        body = list(body)
        # (external: the module's sites.c registers the body by that name; -fvisibility=hidden keeps it the library's)
        body[0] = f'void {fname(entry)}_original(Cpu *c) {{'
        return [f'void {fname(entry)}(Cpu *c) {{',
                f'    if (__builtin_expect(*(volatile uint32_t *)(uintptr_t){hx(entry)} != {orig:#x}, 0)) {{'
                f' {entry_nonoriginal(entry, orig)} }}',
                f'    {fname(entry)}_original(c);',
                '}'] + body

    def mid_check(self, a, code):
        """The check of the instruction at `a`: `code` is its C (its original, which runs while the word is the
        original's)."""
        site = self.mid[a]
        orig = site['orig']
        # (a mid site is an instruction inside a function: the lifted code runs it, so unless the manifest names it, the
        # word was written by the mod)
        known = {int(w, 0) for w in site.get('writes', []) if site.get('write', '').startswith('insn')}
        if known and orig not in known:
            self.warnings.append((site, f'the word the game has there ({orig:#x}) is not one of its "writes": it prints'
                                         f' what it sees'))
        # (the original's C as it is: a bcond's if/goto of the function's labels; one statement of the block)
        return [f'{sitelabel(a)}:;',
                f'    if (__builtin_expect(*(volatile uint32_t *)(uintptr_t){hx(a)} != {orig:#x}, 0)) {{',
                f'      {mid_nonoriginal(a)}',
                f'    }} else {{ {" ".join(code)} }}']

    def prologue(self, fns):
        """What a file needs before its functions: the runtime's declarations (not inside a function body, where the
        next one that uses them is a use of an out-of-scope declaration), and the entry sites' lifted bodies (a file's
        checks call them)."""
        entries = [a for a in fns if a in self.entry]
        if not entries and not any(a in self.mid for a in fns):
            return []
        out = ['extern void codemod_enter(Cpu *c, uint64_t addr, uint32_t w);',
               'extern int codemod_exec(Cpu *c, uint64_t addr, uint32_t w);']
        out += [f'void {fname(a)}_original(Cpu *c);' for a in sorted(entries)]
        return out

    def file(self):
        """The module's <module>_sites.c: every site registered with the runtime (a constructor), and the log line."""
        out = [f'// {self.gen.name}\'s code mod sites ({self.path}): {len(self.by_addr)} '
               f'({len(self.entry)} entry, {len(self.mid)} mid), from {self.mod or "?"}. tools/gen.py --sites made this; the '
               f'code itself is in the chunk files.\n',
               '#include "cpu.h"\n', '#include <stdint.h>\n', '#include <stdio.h>\n\n',
               'extern void codemod_register_site(uint64_t addr, uint32_t orig, int kind, GuestFn original, const char *module);\n']
        if self.entry:
            out += [f'void {fname(a)}_original(Cpu *c);\n' for a in sorted(self.entry)]
        out.append('\n')
        out.append(f'__attribute__((constructor)) static void {self.gen.name}_sites(void) {{\n')
        for a, site in sorted(self.by_addr.items()):
            if site['kind_site'] == 'entry':
                out.append(f'    codemod_register_site({hx(a)}, {site["orig"]:#x}, 0, {fname(a)}_original, "{self.gen.name}");'
                           f'  // {site["name"]} ({site["write"]})\n')
            else:
                decoded = site.get('decoded', [])
                what = ', '.join(f'{w:#x} {k or "?"}' for w, k, _ in decoded) or site.get('write', '?')
                out.append(f'    codemod_register_site({hx(a)}, {site["orig"]:#x}, 1, 0, "{self.gen.name}");'
                           f'  // {site["name"]} ({what})\n')
        out.append('}\n')
        return ''.join(out)


def write_if_changed(path, text):
    """Leaves unchanged chunks untouched so make only recompiles what a patch affected."""
    try:
        with open(path) as f:
            if f.read() == text:
                return
    except FileNotFoundError:
        pass
    with open(path, 'w') as f:
        f.write(text)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('name')
    ap.add_argument('nso')
    ap.add_argument('base', type=lambda s: int(s, 0))
    ap.add_argument('outdir')
    ap.add_argument('--hle')
    ap.add_argument('--chunk', type=int, default=1500)  # functions per file at most
    ap.add_argument('--chunk-bytes', type=int, default=1500000)  # and about this much C (even compile times)
    ap.add_argument('--big-fn', type=int, default=100000)  # bytes of C from which a function gets its own file
    ap.add_argument('--limit', type=int, default=0)
    ap.add_argument('--simd', choices=('asm', 'c'),
                    default='asm' if platform.machine().lower() in ('arm64', 'aarch64') else 'c')
    ap.add_argument('--br-all', action='store_true')  # every br: any instruction of its function (a code mod's module)
    ap.add_argument('--sites')  # a code mod's manifest: this module's live sites (data/mods/smoo-plus/*.json)
    ap.add_argument('--hle-funcs')  # the runtime's HLE_FUNC names (a packaged build: gamelib-src/hle_funcs.txt)
    args = ap.parse_args()

    t0 = time.time()
    m = Module(args.name, args.nso, args.base, args.simd)
    m.br_all = args.br_all
    if args.sites:
        m.sites = Sites(m, args.sites)
        m.sites.report(lambda line: print(line, file=sys.stderr))
        if m.sites.errors:
            print(f'{args.name}: {len(m.sites.errors)} site(s) not found in {args.sites}: nothing written', file=sys.stderr)
            sys.exit(1)
        for a, site in sorted(m.sites.by_addr.items()):
            kind, what = codemod_decode(site['orig'])
            print(f'{args.name}: site {site["kind_site"]} {site["name"]} -> {a:#x} ({site["kind"]} {site["write"]})'
                  f' live word {site["orig"]:#x} ({what}), lifted {site["lifted"]}', file=sys.stderr)
    starts = m.boundaries()
    hle = {}
    if args.hle and os.path.exists(args.hle):
        want = {l.strip() for l in open(args.hle) if l.strip() and not l.startswith('#')}
        for name, info, shndx, value, size in m.nso.syms:
            if shndx and name in want:
                hle[args.base + value] = name
        # (a build without the names, e.g. Odyssey 1.4.1's main: the replacements by address)
        for addr, name in rebase_hle(m.build, args.base).items():
            if name in want:
                hle[addr] = name
    # A code mod's sdk: every function the runtime implements by name (HLE_FUNC, runtime/**/*.c) gets the host's
    # implementation as its body too. The game's imports of them are bound to the host at load (runtime/loader.c), but a
    # code mod finds the SDK's functions itself (LibHakkun's symbol database) and calls their bodies - nn::nifm's, NVN's
    # bootstrap, swkbd's - which would run the console's code against services the runtime only stubs.
    if m.sites and args.name == 'sdk':
        # (the names: --hle-funcs, which a packaged build ships as gamelib-src/hle_funcs.txt - there is no runtime/ next
        # to its generator; else the checkout's runtime/, as before)
        if args.hle_funcs:
            try:
                names = set(read_hle_funcs(args.hle_funcs))
            except OSError as e:
                print(f'{args.name}: --hle-funcs {args.hle_funcs}: {e}', file=sys.stderr)
                sys.exit(1)
            where = args.hle_funcs
        else:
            rt = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'runtime')
            names = set(hle_func_names(rt))
            where = os.path.normpath(rt)
        # (only the families a code mod calls that the SDK's own start-up doesn't: nifm's network state, swkbd's
        # keyboard, NVN's bootstrap - replacing every HLE_FUNC body hangs the SDK's init in its own internal calls;
        # tools/hle_funcs.py's mod_call_names: one copy of the tuple, and the one the modded library's id hashes)
        mod_calls = set(mod_call_names(names))
        if not mod_calls:
            # (an empty list is the old bug: the library's SDK bodies run the console's code and the mod aborts at boot)
            print(f'{args.name}: a code mod\'s sdk needs the runtime\'s HLE_FUNC names (nn::nifm, nn::swkbd,'
                  f' nvnBootstrapLoader, nvnDeviceGetProcAddress) and {where} has none: a package ships them as'
                  f' gamelib-src/hle_funcs.txt (--hle-funcs <file>, made by tools/hle_funcs.py); a checkout has'
                  f' runtime/ next to tools/', file=sys.stderr)
            sys.exit(1)
        for name, info, shndx, value, size in m.nso.syms:
            if shndx and name in mod_calls and args.base + value not in hle:
                m.hle_dyn[args.base + value] = name
        print(f'{args.name}: {len(m.hle_dyn)} functions the runtime implements by name: their bodies call it',
              file=sys.stderr)

    # Partition text into functions; any branch/call target outside its function becomes a new
    # boundary (splitting the containing function) until a fixpoint is reached.
    start_set = set(starts)
    for i, w in enumerate(m.words):
        if (w & 0xFC000000) == 0x94000000:
            t = m.lo + i * 4 + sext26(w) * 4
            if m.in_text(t):
                start_set.add(t)
    # Code addresses materialized in registers (callbacks, vtables built at runtime): ADR, or
    # ADRP followed shortly by ADD on the same register.
    adrp_regs = {}

    def jump_table_base(i, rd):
        """--br-all (a clang-built code mod): the ADR'd register is a jump table's base - added to a scaled index and
        branched to (adr xB, base; ldrb wI, [table, idx]; add xB, xB, xI, lsl #2; br xB). Its targets are inside the
        function, which must not be split there."""
        for k in range(i + 1, min(i + 8, len(m.words))):
            w2 = m.words[k]
            if ((w2 & 0xFF200000) == 0x8B000000 or (w2 & 0xFFE00000) == 0x8B200000) and ((w2 >> 5) & 31) == rd:
                rdd = w2 & 31
                return any((m.words[j] & 0xFFFFFC1F) == 0xD61F0000 and ((m.words[j] >> 5) & 31) == rdd
                           for j in range(k + 1, min(k + 4, len(m.words))))
        return False

    for i, w in enumerate(m.words):
        pc = m.lo + i * 4
        if (w & 0x9F000000) == 0x10000000:  # ADR
            imm = ((w >> 5) & 0x7FFFF) << 2 | ((w >> 29) & 3)
            if imm & (1 << 20):
                imm -= 1 << 21
            if m.in_text(pc + imm) and not (m.br_all and jump_table_base(i, w & 31)):
                start_set.add(pc + imm)
        elif (w & 0x9F000000) == 0x90000000:  # ADRP
            imm = ((w >> 5) & 0x7FFFF) << 2 | ((w >> 29) & 3)
            if imm & (1 << 20):
                imm -= 1 << 21
            adrp_regs[w & 31] = ((pc & ~0xFFF) + (imm << 12), i)
        elif (w & 0xFFC00000) == 0x91000000:  # ADD (imm, 64-bit, no shift)
            rn, rd = (w >> 5) & 31, w & 31
            if rn in adrp_regs and i - adrp_regs[rn][1] <= 8:
                t = adrp_regs[rn][0] + ((w >> 10) & 0xFFF)
                if m.in_text(t):
                    start_set.add(t)
    if m.sites:
        # an entry site is a function: one wherever the boundaries have none (the containing function is split there)
        for a in sorted(m.sites.entry):
            if a not in start_set:
                start_set.add(a)
                m.sites.added.append(a)
                print(f'{args.name}: entry site {a:#x} ({m.sites.entry[a]["name"]}) is not a function start: added as one',
                      file=sys.stderr)
    scanned = {}
    rounds = 0
    while True:
        rounds += 1
        order = sorted(start_set)
        new = set()
        for i, a in enumerate(order):
            end = order[i + 1] if i + 1 < len(order) else m.hi
            key = (a, end)
            if key not in scanned:
                scanned[key] = m.scan(a, end)
            new |= scanned[key][1] - start_set
        if not new:
            break
        start_set |= new
    entries = {}
    for i, a in enumerate(order):
        end = order[i + 1] if i + 1 < len(order) else m.hi
        labels, ext, tables = scanned[(a, end)]
        entries[a] = (end, labels, tables)
    print(f'{args.name}: {len(starts)} boundaries, {len(entries)} functions, {rounds} rounds, {dict(m.stats)}, '
          f'{time.time() - t0:.0f}s', file=sys.stderr)

    os.makedirs(args.outdir, exist_ok=True)
    order = sorted(entries)
    if args.limit:
        order = order[:args.limit]
    if m.sites:
        # what has to have been written: every site (the trim above: the rest isn't here at all)
        missing = sorted(a for a in m.sites.by_addr if a not in order)
        if args.limit and missing:
            print(f'{args.name}: site warning {len(missing)} site(s) outside --limit: not generated', file=sys.stderr)
        for a in sorted(set(m.sites.entry) & set(order)):
            print(f'{args.name}: entry site {a:#x}', file=sys.stderr)
        for a in sorted(set(m.sites.mid) & set(order)):
            e = max(x for x in order if x <= a)
            print(f'{args.name}: mid site {a:#x} in f_{e:x} ({m.sites.mid[a]["name"]})', file=sys.stderr)
    nchunks = 0
    ci = 0
    pending = None  # (address, lines, refs) of a big function that starts the next file
    while ci < len(order) or pending:
        body, refs, size, fns = [], set(), 0, []
        while (pending or ci < len(order)) and len(fns) < args.chunk and size < args.chunk_bytes:
            if pending:
                a, lines, r = pending
                pending = None
            else:
                a = order[ci]
                ci += 1
                end, labels, tables = entries[a]
                lines = m.emit_function(a, end, labels, tables, hle)
                r = getattr(m, '_refs', set())
                m._refs = set()
            n = sum(len(l) + 1 for l in lines)
            if n > args.big_fn and fns:  # (a big function gets a file of its own: they compile in parallel)
                pending = (a, lines, r)
                break
            body += lines
            size += n
            fns.append(a)
            refs |= r
            if n > args.big_fn:
                break
        path = os.path.join(args.outdir, f'{args.name}_{nchunks:03d}.c')
        # simd.h always: the wide-screen patch (tools/odyssey_patches.py) uses its FP_SETS/VSF32 macros, and on
        # AArch64 hosts (--simd asm) cpu.h does not include it. Unused statics are dropped, so --simd c is unaffected.
        text = ['#include "cpu.h"\n', '#include "simd.h"\n']
        # (a code mod's sites: file scope, before the functions that use them - tools/gen.py Sites)
        text += [p + '\n' for p in (m.sites.prologue(fns) if m.sites else [])]
        text += [f'void {fname(r)}(Cpu *c);\n' for r in sorted(refs)]
        text += [f'void {sanitize(hle[a])}(Cpu *c);\n' for a in sorted(set(hle) & set(fns))]
        text += ['\n'.join(body), '\n']
        write_if_changed(path, ''.join(text))
        nchunks += 1
        # (progress lines: make gen's output)
        print(f'{args.name}: progress {ci}/{len(order)} files {nchunks}', file=sys.stderr, flush=True)
    for fn in os.listdir(args.outdir):  # an earlier run's extra chunks
        mm = re.fullmatch(re.escape(args.name) + r'_(\d{3})\.c', fn)
        if mm and int(mm.group(1)) >= nchunks:
            os.remove(os.path.join(args.outdir, fn))
    import io
    with io.StringIO() as f:
        f.write('#include "cpu.h"\n')
        for a in order:
            f.write(f'void {fname(a)}(Cpu *c);\n')
        f.write(f'const uint64_t {args.name}_fn_addrs[] = {{\n')
        f.write(',\n'.join(hx(a) for a in order))
        f.write('};\n')
        f.write(f'const GuestFn {args.name}_fn_ptrs[] = {{\n')
        f.write(',\n'.join(fname(a) for a in order))
        f.write('};\n')
        f.write(f'const uint64_t {args.name}_fn_count = {len(order)};\n')
        write_if_changed(os.path.join(args.outdir, f'{args.name}_table.c'), f.getvalue())
    if m.sites:
        write_if_changed(os.path.join(args.outdir, f'{args.name}_sites.c'), m.sites.file())
        print(f'{args.name}: {len(m.sites.by_addr)} code mod sites ({len(m.sites.entry)} entry, {len(m.sites.mid)} mid), '
              f'{len(m.sites.warnings)} warning(s)', file=sys.stderr)
    print(f'{args.name}: wrote {nchunks} chunks, {time.time() - t0:.0f}s total', file=sys.stderr)


if __name__ == '__main__':
    main()
