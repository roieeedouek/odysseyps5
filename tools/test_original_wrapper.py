"""Compile the actual generator's wrapper around a small original C body."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest
from gen import entry_nonoriginal, fname, hx, wrap_original

HEAD = ('#include <stdint.h>\n#include <assert.h>\n#include <string.h>\n'
        'typedef struct {uint64_t x[31];} Cpu;\ntypedef void (*GuestFn)(Cpu *);\n')


class OriginalWrapperTests(unittest.TestCase):
    def build_and_run(self, source, name):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            code, binary = root/f'{name}.c', root/('fixture.exe' if os.name == 'nt' else 'fixture')
            code.write_text(source)
            subprocess.run([os.environ.get('CC', 'clang'), '-O2', '-Werror', str(code), '-o', str(binary)], check=True,
                           timeout=60)
            subprocess.run([str(binary)], check=True, timeout=10)

    def test_direct_and_indirect_calls_keep_original_and_allow_interception(self):
        entry = 0x7000123400
        body = [f'void {fname(entry)}(Cpu *c) {{', '    c->x[0] += 3;', '}']
        wrapped = wrap_original(entry, body, 'intercept')
        self.assertTrue(body[0].startswith('void '), 'Wrapping must not modify the caller\'s body')
        source = HEAD + '\n'.join(wrapped)
        source += '\nvoid intercept(Cpu *c, GuestFn original) { if (c->x[0] == 7) {c->x[0] = 107; return;} original(c); c->x[0] *= 2;}\n'
        source += f'int main(void) {{ Cpu c = {{0}}; c.x[0]=1; {fname(entry)}(&c); assert(c.x[0]==8); '
        source += f'GuestFn indirect={fname(entry)}; c.x[0]=1; indirect(&c); assert(c.x[0]==8); '
        source += 'c.x[0]=7; indirect(&c); assert(c.x[0]==107); return 0;}\n'
        self.build_and_run(source, 'wrapper')

    def test_an_entry_site_around_a_wrapper_keeps_one_body_name(self):
        # An ORIGINAL_WRAPPERS entry that a code mod's manifest also names. wrap_original leaves f_X calling the wrapper
        # (here "intercept", which calls f_X_original); Sites.wrap_entry's check goes around it all, and the body it names
        # is that same f_X_original - no longer static, as <module>_sites.c registers it. One function, so the wrapper's
        # original_function and the runtime's original are the same, and every part links.
        entry = 0x7000123400
        orig, mod = 0x14000000, 0x14000002
        body = [f'void {fname(entry)}(Cpu *c) {{', '    c->x[0] += 3;', '}']
        wrapped = wrap_original(entry, body, 'intercept')
        self.assertEqual(wrapped[0], f'static void {fname(entry)}_original(Cpu *c) {{')
        self.assertEqual(wrapped[3], 'void intercept(Cpu *, GuestFn);')
        self.assertEqual(wrapped[4], f'void {fname(entry)}(Cpu *c) {{ intercept(c, {fname(entry)}_original); }}')
        # (the shapes are Sites.wrap_entry's: the check around the body, and its taken branch is entry_nonoriginal's)
        after = entry_nonoriginal(entry, orig)
        self.assertIn(f'codemod_enter(c, {hx(entry)}, w)', after)
        # (Sites.wrap_entry's check: one read of live_word where the game's code has its word, the taken branch running
        # codemod_enter, and the body otherwise. "intercept" doubles x0, "codemod_enter" makes it 1000 + the word.)
        check = [f'void {fname(entry)}(Cpu *c) {{',
                 '    memcpy(&word, &live_word, 4);',
                 f'    if (__builtin_expect(word != 0x{orig:x}, 0)) {{ codemod_enter(c, {hx(entry)}, word); return; }}',
                 f'    {fname(entry)}_original(c);',
                 '}']
        wrapper_call = wrapped[4].split('{ ', 1)[1]
        source = HEAD + 'static uint32_t live_word, word;\n'
        source += 'extern void codemod_enter(Cpu *c, uint64_t addr, uint32_t w);\n'
        source += f'void {fname(entry)}_original(Cpu *c);\nvoid {fname(entry)}_wrapper(Cpu *c);\nvoid intercept(Cpu *, GuestFn);\n'
        source += '\n'.join(check) + '\n'
        source += '\n'.join([wrapped[0][len('static '):]] + wrapped[1:3]) + '\n'
        source += wrapped[3] + '\n'
        source += f'void {fname(entry)}_wrapper(Cpu *c) {{ {wrapper_call}\n'
        source += 'void intercept(Cpu *c, GuestFn original) { original(c); c->x[0] *= 2; }\n'
        source += 'void codemod_enter(Cpu *c, uint64_t a, uint32_t w) { (void)a; c->x[0] = 1000 + w; }\n'
        # (what the lifted code calls: f_X - the check, the wrapper, the body; what the module's sites.c passes to the
        # runtime: f_X_original. A changed word: neither of those, but the mod's code. x0 in: 1.)
        source += f'int main(void) {{ Cpu c = {{0}}; GuestFn site = {fname(entry)}; '
        source += f'live_word = 0x{mod:x}; c.x[0]=1; site(&c); assert(c.x[0] == 1000 + 0x{mod:x}); '
        source += 'return 0;}\n'
        self.build_and_run(source, 'site_and_wrapper')


if __name__ == '__main__':
    unittest.main()
