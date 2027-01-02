#!/usr/bin/env python3
"""Holds a g_builds entry of server/src/patcher.c against the eboot it is for (the eboots stay out of the repo).

  python3 tests/build_table_test.py 1690 <folder of that build>   (needs capstone and unicorn)

<dir> has eboot.bin, and it or the folder above has dynlib/eboot.json (PS5VR-repo tools/ps5_dynlib.py --out). Checks: every URL site's text, every
hook's and trace's PLT entry and GOT slot against each other and the import they are for, every code patch's original
bytes and that its jumps land on an instruction, that no code but the PLT entries uses the hooks' GOT slots, the cache
branch, the stub padding, that what we keep in the game's memory is in padding and not in something of the game's, and
runs the game's std::string constructor in Unicorn on the token text as the fetcher stub calls it."""
import base64, hashlib, json, re, struct, sys
from pathlib import Path
import capstone
from unicorn import Uc, UC_ARCH_X86, UC_MODE_64, UC_HOOK_CODE
from unicorn.x86_const import *

ROOT = Path(__file__).resolve().parent.parent
v, d = sys.argv[1], Path(sys.argv[2])
src = (ROOT / 'server/src/patcher.c').read_text()
elf = (d / 'eboot.bin').read_bytes()
phoff, = struct.unpack_from('<Q', elf, 0x20)
phnum, = struct.unpack_from('<H', elf, 0x38)
segs = [struct.unpack_from('<IIQQQQQQ', elf, phoff + 56 * i) for i in range(phnum)]
loads = [s for s in segs if s[0] == 1 and s[1]]
bad = 0


def check(name, ok, more=''):
    global bad
    bad += not ok
    print(('ok   ' if ok else 'FAIL ') + name + (f'  {more}' if more else ''))


def at(va, n):
    for _, _, off, vaddr, _, fsz, _, _ in loads:
        if vaddr <= va and va + n <= vaddr + fsz:
            return elf[off + va - vaddr:off + va - vaddr + n]
    return None


def seg(va):
    return next((s for s in loads if s[3] <= va < s[3] + s[6]), None)


def block(kind):
    return re.search(r'%s_%s\[\] = \{(.*?)\n\};' % (kind, v), src, re.S).group(1)


ver = f'0{v[0]}.{v[1:]}.000'
ent = re.search(r'\{"%s", SITES_%s, [^,]*\), (0x[0-9a-f]+),\s*\{([^}]*)\},\s*\{([^}]*)\},\s*TRACE_%s, NTRACE_%s, (.*?),\s*'
                r'CODE_%s, [^,]*, (.*?)\},\n' % (re.escape(ver), v, v, v, v), src, re.S)
num = lambda t: [int(x, 0) for x in t.replace('\n', ' ').split(',') if x.strip()]
stub_area, got, plt = int(ent.group(1), 16), num(ent.group(2)), num(ent.group(3))
ring, issuer, jae, _, _, _, f_id, f_code, ctor, strdata = num(ent.group(4))
tail = [x.strip() for x in ent.group(5).split(',')]
enc, mac, stub_len = int(tail[0], 0), int(tail[1], 0), int(tail[2], 0) or 0x1800

imports = {}


def walk(o):
    if isinstance(o, dict):
        if o.get('plt') and o.get('got'):
            imports[int(o['plt'], 16)] = (int(o['got'], 16), o['nid'], o.get('name'))
        for x in o.values():
            walk(x)
    elif isinstance(o, list):
        for x in o:
            walk(x)


walk(json.loads(next(x for x in (d, d.parent) if (x / 'dynlib').is_dir()).joinpath('dynlib/eboot.json').read_text()))
sites = re.findall(r'\{(0x[0-9a-f]+), T_(\w+), "(\w*)"\}', block('SITES'))
texts = {'API': 'https://{service}.{stage}.{base_domain}/', 'STATIC': 'https://', 'PORTAL': 'https://'}
wrong = [s for s in sites if not (at(int(s[0], 16), 9) or b'').startswith(b'https://') or
         (s[2] and s[2].encode() not in at(int(s[0], 16), 96).split(b'\0')[0] + b'')]
check(f'{len(sites)} URL sites hold their templates', len(sites) == 30 and not wrong, str(wrong[:3]) if wrong else '')
pairs = [(p, g) for p, g in zip(plt, got)]
check(f'{len(pairs)} hooks: PLT entry and GOT slot of the same import',
      len(got) == len(plt) == 27 and all(p in imports and imports[p][0] == g for p, g in pairs))
# The patcher changes the PLT entries and leaves the slots to the console's linker, so a call that read its slot directly
# would miss its stub: no other instruction may have one of them as its [rip + offset].
text, others = loads[0], []
code = elf[text[2]:text[2] + text[5]]
for m in re.finditer(rb'[\x05\x0d\x15\x1d\x25\x2d\x35\x3d](?=(.{4}))', code, re.S):
    end = text[3] + m.start() + 5
    to = end + int.from_bytes(m.group(1), 'little', signed=True)
    if got[0] - 0x1000 < to < got[0] + 0x1000 and to in got and end - 6 not in plt:
        others.append(hex(end))
check('hooks: only their PLT entries use the GOT slots', not others, ' '.join(others))
ref = re.search(r'\{"01\.710\.000".*?\{([^}]*)\},\s*\{([^}]*)\}', src, re.S)
r710 = {}
j = ROOT / 'dumps/1.710/dynlib/eboot.json'
if j.exists():
    mine, imports = imports, {}
    walk(json.loads(j.read_text()))
    want = [imports[p][1] for p in num(ref.group(2))]
    imports = mine
    check('hooks: the same imports as 1.710, in the same order', [imports[p][1] for p in plt] == want)
tr = re.findall(r'\{(0x[0-9a-f]+), (0x[0-9a-f]+), "([^"]+)"', block('TRACE'))
check(f'{len(tr)} traced imports', all(imports.get(int(p, 16), (0,))[0] == int(g, 16) and
                                      (imports[int(p, 16)][2] in (None, n) or n.endswith(imports[int(p, 16)][1])) for p, g, n in tr))
md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)


def function(va):
    a = va & ~15
    while at(a - 1, 1) not in (b'\xcc', b'\xc3') or at(a, 1) != b'\x55':
        a -= 16
    return a


def boundary(va, start):
    return any(i.address == va for i in md.disasm(at(start, va - start + 16), start))


for va, n, orig, new, what in re.findall(r'\{(0x[0-9a-f]+), (\d+), \{([^}]*)\},\s*\{([^}]*)\}, "([^"]+)"', block('CODE')):
    va, n, orig, new = int(va, 16), int(n), bytes(num(orig)), bytes(num(new))
    ok = len(orig) == len(new) == n and at(va, n) == orig
    f = function(va)
    jump = next((i for i in md.disasm(new, va) if i.mnemonic == 'jmp'), None)
    if jump:
        ok = ok and boundary(va, f) and boundary(int(jump.op_str, 16), f)
    elif n > 4:
        ok = ok and boundary(va, f) and boundary(va + n, f)
    check(f'code patch {va:#x}: {what}', ok)
if jae:
    check('cache TTL branch is a short jae', at(jae, 1) == b'\x73' and boundary(jae, function(jae)))
text = loads[0]
end = text[3] + text[5]
check('stub area: between the end of text and the next segment',
      end <= stub_area and stub_area + stub_len <= min(s[3] for s in loads if s[3] > text[3]) + 0x10, f'{end:#x}')
# What the patcher keeps in the game's memory has to be where the game has nothing of its own: in the padding between the
# end of a segment's memory and the end of its last 16 KiB page. An address inside a segment is the game's even when no
# instruction names it: 1.710's text was 0x240 bytes into a table and 1.690's in a 5 MiB memory pool, and code only names
# the start of either. Besides that
#  - the callback slots and the trace ring are written by the game's own threads, so their segment has to be writable; the
#    sign-in text is only read, so the read-only data will do. Code pages can't be read by the game.
#  - not behind GNU_RELRO: the loader makes those pages read-only again after relocation (that broke 1.690 once).
#  - no instruction refers to the place: the padding really is unused.
PG = 0x4000
up = lambda x: (x + PG - 1) & ~(PG - 1)
relro = [(x[3], up(x[3] + x[6])) for x in segs if x[0] == 0x6474e552]
mapped = [x for x in segs if x[0] == 1 and x[1]]
slots = int(tail[4], 0) if len(tail) > 4 else 0
own = [('sign-in text', strdata, 0x100 + 21, 4)] if strdata else []
own += [('callback slots', slots or ring + 0xC00, 0x28, 2)]
own += [('trace ring', ring, 16 + 64 * 32, 2)] if ring else []


def references(windows, step=0x10000):
    """{address: [instructions]} for every [rip + offset] in the code that lands in one of the (from, to) windows. The upper
    half of the offset is known for a stretch of code and a window, which leaves few places to disassemble."""
    found = {}
    for c in range(0, len(code), step):
        tops = {(x >> 16) & 0xffff for lo, hi in windows for x in (*range(lo - c - step - 16, hi - c, 0x10000), hi - c)}
        rx = re.compile(rb'[\x05\x0d\x15\x1d\x25\x2d\x35\x3d](?=(..(?:' +
                        b'|'.join(re.escape(struct.pack('<H', x)) for x in sorted(tops)) + rb')))', re.S)
        for m in rx.finditer(code, c, min(c + step + 5, len(code))):
            q, off = m.start() + 1, int.from_bytes(m.group(1), 'little', signed=True)
            if q > c + step or not any(lo - 4 <= q + 4 + off < hi for lo, hi in windows):
                continue
            f = q & ~15
            while f > 0 and not (code[f] == 0x55 and code[f - 1] in (0xcc, 0xc3, 0x90, 0x0b)):
                f -= 16
            i = next((i for i in md.disasm(code[f:q + 16], f) if i.address + i.size > q), None)
            r = i and re.search(r'rip ([+-]) (0x[0-9a-f]+|\d+)', i.op_str)
            if r and i.address < q and int(r[2], 0) * (1 if r[1] == '+' else -1) == off:
                found.setdefault(i.address + i.size + off, []).append(f'{i.address:#x} {i.mnemonic} {i.op_str}')
    return found


used = references([(a, a + n) for _, a, n, _ in own])
for name, a, n, need in own:
    s = next((x for x in mapped if x[3] + x[6] <= a and a + n <= up(x[3] + x[6])), None)
    inside = next((x for x in mapped if x[3] < a + n and a < x[3] + x[6]), None)
    hits = [(t, i[0]) for t, i in sorted(used.items()) if a <= t < a + n]
    why = ''
    if inside:
        near = references([(a - 0x3000, a + n)])
        why = f"the game's own memory ({inside[3]:#x} to {inside[3] + inside[6]:#x})"
        if near:
            why += f', after {max(near):#x}, which {near[max(near)][0]} uses'
    elif not s:
        why = 'not mapped'
    elif not s[1] & need:
        why = 'the game can\'t ' + ('read' if need == 4 else 'write') + ' there'
    elif any(lo < a + n and a < hi for lo, hi in relro):
        why = 'read-only again after relocation (GNU_RELRO)'
    elif hits:
        why = f'{hits[0][1]} uses {hits[0][0]:#x}'
    check(f'{name} {a:#x}: padding that is not the game\'s', not why, why)
check('they don\'t overlap', all(x is y or x[1] + x[2] <= y[1] or y[1] + y[2] <= x[1] for x in own for y in own))
check('issuer and keys are in writable data', all(seg(a) and seg(a)[1] & 2 for a in (issuer, enc, mac) if a))

# the fetcher stub: r15 = out, rsi = text, rdx = its length, call the constructor
if ctor:
    u = Uc(UC_ARCH_X86, UC_MODE_64)
    for s in loads:
        lo, hi = s[3] & ~(PG - 1), up(s[3] + s[6])
        u.mem_map(lo, hi - lo)
        u.mem_write(s[3], elf[s[2]:s[2] + s[5]])
    STACK, HEAP, OUT, STOP = 0x7f0000000000, 0x600000000, 0x700000000, 0x500000000
    for a in (STACK, HEAP, OUT, STOP):
        u.mem_map(a, 0x20000)
    cookie = next((int(m[2], 16) + i.address + i.size for i in md.disasm(at(ctor, 0x60), ctor)
                  for m in [re.match(r'(r\d+|rax), qword ptr \[rip \+ (0x[0-9a-f]+)\]', i.op_str)] if i.mnemonic == 'mov' and m), None)
    if cookie:
        u.mem_write(cookie, struct.pack('<Q', OUT + 0x8000))
    brk, seen = [HEAP], []

    def nid_of(name):
        h = hashlib.sha1(name.encode() + bytes.fromhex('518D64A635DED8C1E6B039B1C3E55230')).digest()
        return base64.b64encode(h[:8][::-1]).decode()[:11].replace('/', '-')

    libc = {nid_of(n): n for n in ('strlen', 'memcpy', 'memmove', 'memset', '_Znwm', 'malloc')}

    def ret(uc, value):
        sp = uc.reg_read(UC_X86_REG_RSP)
        uc.reg_write(UC_X86_REG_RAX, value)
        uc.reg_write(UC_X86_REG_RIP, struct.unpack('<Q', uc.mem_read(sp, 8))[0])
        uc.reg_write(UC_X86_REG_RSP, sp + 8)

    def cstr(uc, a):
        return bytes(uc.mem_read(a, 0x400)).split(b'\0')[0]

    def hook(uc, a, n, _):
        if a not in imports:
            i = next(md.disasm(bytes(uc.mem_read(a, 15)), a), None)  # Unicorn has no AVX: the constructor zeroes with it
            if i and i.mnemonic == 'vxorps' and len(set(i.op_str.split(', '))) == 1:
                uc.reg_write(UC_X86_REG_RIP, a + i.size)
            elif i and i.mnemonic == 'vmovups' and re.match(r'[xy]mmword ptr \[rdi\], [xy]mm0$', i.op_str):
                uc.mem_write(uc.reg_read(UC_X86_REG_RDI), bytes(32 if i.op_str[0] == 'y' else 16))
                uc.reg_write(UC_X86_REG_RIP, a + i.size)
            return
        name = libc.get(imports[a][1], imports[a][1])
        rdi, rsi, rdx = (uc.reg_read(r) for r in (UC_X86_REG_RDI, UC_X86_REG_RSI, UC_X86_REG_RDX))
        seen.append(name)
        if name == 'strlen':
            ret(uc, len(cstr(uc, rdi)))
        elif name in ('memcpy', 'memmove'):
            uc.mem_write(rdi, bytes(uc.mem_read(rsi, rdx)))
            ret(uc, rdi)
        elif name == 'memset':
            uc.mem_write(rdi, bytes([rsi & 255]) * rdx)
            ret(uc, rdi)
        elif name not in ('_Znwm', 'malloc'):
            raise RuntimeError(f'the constructor calls {name}')
        else:
            brk[0] += (rdi + 31) & ~15
            ret(uc, brk[0] - ((rdi + 31) & ~15))

    u.hook_add(UC_HOOK_CODE, hook)
    for text_ in (b'gt7localauthcode0001', b'short', b'eyJ' + b'A' * 190 + b'.sig'):
        u.mem_write(strdata, text_ + b'\0')
        u.mem_write(OUT, b'\xee' * 0x40)
        sp = STACK + 0x10000 - 8
        u.mem_write(sp, struct.pack('<Q', STOP))
        for r, x in ((UC_X86_REG_RSP, sp), (UC_X86_REG_RDI, OUT), (UC_X86_REG_RSI, strdata), (UC_X86_REG_RDX, len(text_))):
            u.reg_write(r, x)
        del seen[:]
        try:
            u.emu_start(ctor, STOP, count=200000)
            b = bytes(u.mem_read(OUT, 0x40))
            base = 8 if v in ('1670', '1690', '1700') else 0
            size, cap = struct.unpack_from('<QQ', b, base + 0x10)
            ptr = struct.unpack_from('<Q', b, base)[0] if cap >= 16 else OUT + base
            ok = size == len(text_) and bytes(u.mem_read(ptr, size + 1)) == text_ + b'\0' and b[base + 0x20:] == b'\xee' * (0x20 - base)
            check(f'the game\'s string of {len(text_)} characters', ok, f'cap {cap}, calls {seen}')
        except Exception as e:
            check(f'the game\'s string of {len(text_)} characters', False, f'{e} at {u.reg_read(UC_X86_REG_RIP):#x} calls {seen}')
print(f'{bad} failed' if bad else 'all passed')
sys.exit(1 if bad else 0)
