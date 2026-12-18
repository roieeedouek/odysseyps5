"""The shapes tools/gen.py writes for a code mod's sites, run (the Makefile's test-codemod-sites).

Sites.wrap_entry's entry site (an ORIGINAL_WRAPPERS body too, whose check wraps it) and Sites.mid_check's mid site, the
generator's own functions, around two small bodies - and the same file-scope prologue a chunk with sites gets. The words
both checks read are the page at WORDS, which main() maps: a check whose word differs calls codemod_enter or
codemod_exec, and that - the runtime's own, from runtime/codemod_sites.c - is what the test sees happen. Compiled as the
game code is (-fvisibility=hidden).

    python3 tools/test_codemod_sites_shapes.py > build/test_codemod_sites_gen/shapes.c
"""
import sys

sys.path.insert(0, __file__.rsplit('/', 1)[0])

from gen import Sites, fname  # noqa: E402

B9400000 = 0xB9400000  # (the entry site's word: ldr w0, [x0], the body's first instruction)
WORDS = 0x7000100000  # (the words' page: the test maps it, the checks read there)
ENTRY = 0x7000101000  # (the entry site's function)
MID = 0x7000102000    # (the mid site's function: an instruction inside one - here, its first)


class Fixture(Sites):
    """The Sites the shapes ask: each site's word (and nothing mid_check would warn of: a bl is a word the mod writes)."""

    def __init__(self):
        self.entry = {ENTRY: {'orig': 0xB9400000, 'writes': []}}            # (ldr w0, [x0])
        self.mid = {MID: {'orig': 0x94000002, 'write': 'bl', 'writes': []}}  # (a bl, back at the site + 4)
        self.warnings = []


def move_words(lines):
    """A generated check reads its word at its site's address; here, both sites' words are the page at WORDS (the test
    maps it). The rest of a line - codemod_enter's address, its own site's - is the generator's."""
    at = {f'0x{ENTRY:x}ull': f'0x{WORDS:x}ull', f'0x{MID:x}ull': f'0x{WORDS:x}ull'}
    for line in lines:
        for site, word in at.items():  # (its site's address, called and compared: only the check's read moves)
            if 'volatile' in line and site in line:
                line = line.replace(f'*(volatile uint32_t *)(uintptr_t){site}', f'*(volatile uint32_t *)(uintptr_t){word}')
        yield line


def entry_shape(sites):
    """Sites.wrap_entry around a body: f_X checks the word at ENTRY, then codemod_enter or f_X_original."""
    body = [f'void {fname(ENTRY)}_original(Cpu *c) {{',
            '    c->x[0] += 0x1;',  # (the body ran)
            '    return;',
            '}']
    return list(move_words(sites.wrap_entry(ENTRY, body)))


def mid_shape(sites):
    """Sites.mid_check at a function's first instruction, then the rest of the function (A + 4)."""
    code = [f'    c->x[30] = 0x{MID + 4:x}ull; f_mover(c);']  # (the site's instruction: a bl)
    return [f'void {fname(MID)}(Cpu *c) {{'] + list(move_words(sites.mid_check(MID, code))) + [
        '    c->x[0] += 0x10;',  # (the lifted code goes on at A + 4)
        '    return;',
        '}']


def generate():
    sites = Fixture()
    out = ['// tools/gen.py\'s site shapes, run (tools/test_codemod_sites_shapes.py): a chunk with sites, as generated',
           '// (-fvisibility=hidden), and main().', '',
           '#include "cpu.h"', '#include "simd.h"', '']
    out += sites.prologue([ENTRY])  # (a chunk's file-scope declarations)
    out += ['void f_mover(Cpu *c);', '']
    for lines in (entry_shape(sites), mid_shape(sites)):
        out += lines
        out.append('')
    assert not sites.warnings, sites.warnings
    out += [
        '#include <errno.h>',
        '#include <stdio.h>',
        '#include <string.h>',
        '#include <sys/mman.h>',
        '#include <unistd.h>',
        '',
        'int g_mod_rt = 1;  // (a definition of rt_dispatch takes it)',
        'void rt_fatal_trace(void) { _exit(9); }',
        'static uint32_t *word;',
        'static int g_dispatched;',
        'static uint64_t g_pc;',
        'void rt_dispatch(Cpu *c) { g_dispatched++; g_pc = c->pc; }  // (a site\'s tail call: it ends here)',
        'void f_mover(Cpu *c) { (void)c; }  // (the mid site\'s instruction: a call, back at the site + 4)',
        '',
        '// (a store this compiler may not merge with the next: it folds two of one object at -O1)',
        '// (this compiler folds two stores to one object at -O1 - and one to a word a call just read: each is a call)',
        'static void store(uint32_t w) { *(volatile uint32_t *)word = w; }',
        'int main(void) {',
        f'    void *p = mmap((void *)(uintptr_t)0x{WORDS:x}ull, 0x1000, PROT_READ | PROT_WRITE,',
        '                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);',
        '    if (p == MAP_FAILED) { fprintf(stderr, "shapes: %s\\n", strerror(errno)); return 2; }',
        f'    word = (uint32_t *)(uintptr_t)0x{WORDS:x}ull;',
        '    Cpu c = {0};',
        '    int bad = 0;',
        '    // the entry site: its body\'s word - the check passes and the body runs, by f_X and by its own name',
        f'    *word = 0x{B9400000:x}u; c.x[0] = 0x40; {fname(ENTRY)}(&c);',
        '    bad |= !(c.x[0] == 0x41);',
        f'    c.x[0] = 0x40; {fname(ENTRY)}_original(&c);',
        '    bad |= !(c.x[0] == 0x41);',
        '    // a B there: the check is taken, and it runs the runtime\'s codemod_enter (the test\'s rt_dispatch)',
        f'    store(0x14000000u); g_dispatched = 0; {fname(ENTRY)}(&c);',
        f'    bad |= !(g_dispatched == 1 && g_pc == 0x{ENTRY:x}ull);',
        f'    *word = 0x{B9400000:x}u;  // (the body\'s word again, for the mid site\'s checks - its own in a chunk)',
        f'    bad |= !(*word == 0x{B9400000:x}u && g_dispatched == 1);  // (this message: which test it is)',
        '    // the mid site: its instruction (a bl, back at A + 4: f_mover), then the mod\'s nop, then a B out',
        f'    store(0x94000002u); c.x[0] = 0; {fname(MID)}(&c);',
        '    bad |= !(c.x[0] == 0x10);',
        f'    store(0xD503201Fu); c.x[0] = 0; {fname(MID)}(&c);',
        '    bad |= !(c.x[0] == 0x10);',
        f'    store(0x14000002u); g_dispatched = 0; c.x[0] = 0; {fname(MID)}(&c);',
        '    bad |= !(g_dispatched == 1);',
        '    fprintf(stderr, "  %s   tools/gen.py\'s sites, a chunk with -fvisibility=hidden: %d failed\\n",',
        '            bad ? "FAIL" : "ok  ", bad);',
        '    return bad ? 1 : 0;',
        '}', '']
    return '\n'.join(out) + '\n'


if __name__ == '__main__':
    sys.stdout.write(generate())
