#!/usr/bin/env python3
"""Generate the MIB object files of the IOS source tree.

Replaces mosy, postmosy and mibcomp.perl, which are not in the tree.

  mibgen.py --sysroot SYS --stamp snmp/ifmib --out DIR
      write the files of one MIB into DIR
  mibgen.py --sysroot SYS --stamps LIST --tree TREE
      write the files of every MIB in LIST ("dir base" lines, or the word
      "all" for every MIB in makemibs) into TREE/sys/<dir>/
  mibgen.py --sysroot SYS --check-image --image IMAGE [--stamps LIST]
      compare the model with the object tables of a Cisco image; writes nothing

SYS is the sys directory of the source tree. Exit status 0 means success.
"""
import argparse
import collections
import glob
import os
import re
import struct
import sys

SMI = {     # base type: (type byte in the object table, C type of the field)
    'INTEGER': (0x02, 'long'), 'Integer32': (0x02, 'long'),
    'OCTET': (0x04, 'OctetString *'), 'BITS': (0x04, 'BitString *'),
    'OBJECT': (0x06, 'OID *'),
    'IpAddress': (0x40, 'unsigned long'), 'NetworkAddress': (0x40, 'OctetString *'),
    'Counter': (0x41, 'unsigned long'), 'Counter32': (0x41, 'unsigned long'),
    'Gauge': (0x42, 'unsigned long'), 'Gauge32': (0x42, 'unsigned long'),
    'Unsigned32': (0x42, 'unsigned long'),
    'TimeTicks': (0x43, 'unsigned long'), 'Opaque': (0x44, 'OctetString *'),
    'Counter64': (0x46, 'UInt64 *'),
    'UInteger32': (0x47, 'unsigned long'), 'Uinteger32': (0x47, 'unsigned long'),
}
STATUS = {'read-only': 0x20, 'read-write': 0x21, 'write-only': 0x21, 'read-create': 0x22}
IMAGE_BASE = 0x3000040      # image address = file offset + this
READ_ONLY_TEST = 0x33331f6  # readOnly_test in c2500-i-l.112-8


# ------------------------------------------------------------- .my parser

def decomment(text):
    # String-aware equivalent of mibcomp.perl mib_decomment(): in-line
    # '--...--' pairs are removed, then '--' to end of line.  Unlike the perl
    # two-pass version, quoted strings are protected so DESCRIPTION text
    # containing quotes or '--' survives intact.
    out, i, n = [], 0, len(text)
    while i < n:
        c = text[i]
        if c == '"':
            j = i + 1
            while j < n:
                if text[j] == '\\':
                    j += 2
                    continue
                if text[j] == '"':
                    j += 1
                    break
                j += 1
            out.append(text[i:j])
            i = j
            continue
        if c == '-' and i + 1 < n and text[i + 1] == '-':
            j = text.find('\n', i)
            if j == -1:
                j = n
            m = re.match(r'--.*?--', text[i:j], re.S)
            if m:
                out.append(' ')
                i += m.end()          # continue scanning after the closed pair
            else:
                i = j                 # comment runs to end of line
            continue
        out.append(c)
        i += 1
    return ''.join(out)


TOKEN = re.compile(r'''
    (?P<q>"(?:[^"\\]|\\.)*")
  | (?P<hs>'[0-9A-Fa-f \t\n]*'[hHbB]?)
  | (?P<num>-?\d+)
  | (?P<id>[A-Za-z][A-Za-z0-9_-]*)
  | (?P<op>::=|[{}(),;.|])
  | (?P<ws>\s+)
''', re.X)


def tokenize(text):
    toks, pos, n = [], 0, len(text)
    bad = []
    while pos < n:
        m = TOKEN.match(text, pos)
        if not m:
            bad.append((pos, text[pos]))
            pos += 1
            if len(bad) >= 8:
                break
            continue
        pos = m.end()
        if m.lastgroup == 'ws':
            continue
        toks.append((m.lastgroup, m.group()))
    if bad:
        where = text[max(0, bad[0][0]-80):bad[0][0]+80]
        raise ValueError(f"bad chars {bad}: ...{where!r}")
    return toks

CLAUSE_KWS = {'SYNTAX','MAX-ACCESS','ACCESS','STATUS','DESCRIPTION','REFERENCE',
              'DEFVAL','INDEX','AUGMENTS','UNITS','TYPE-NOTATION','STATUS','::='}


CLAUSE_KWS = {'SYNTAX','MAX-ACCESS','ACCESS','STATUS','DESCRIPTION','REFERENCE',
              'DEFVAL','INDEX','AUGMENTS','UNITS','TYPE-NOTATION','STATUS','::='}


def parse_clauses(vs):
    out, i, n = {}, 0, len(vs)
    def stop(i):
        while i < n and vs[i] not in CLAUSE_KWS:
            i += 1
        return i
    while i < n:
        v = vs[i]
        if v == 'SYNTAX':
            j = stop(i+1); out['syntax'] = ' '.join(vs[i+1:j]); i = j
        elif v in ('MAX-ACCESS', 'ACCESS'):
            out['maxaccess' if v == 'MAX-ACCESS' else 'access'] = vs[i+1]; i += 2
        elif v == 'STATUS':
            out['status'] = vs[i+1]; i += 2
        elif v in ('INDEX', 'AUGMENTS'):
            j, depth, items = i+1, 0, []
            while j < n:
                if vs[j] == '{': depth += 1
                elif vs[j] == '}':
                    depth -= 1
                    if depth == 0: break
                elif depth > 0:
                    items.append(vs[j])
                j += 1
            out['index' if v == 'INDEX' else 'augments'] = items
            i = j + 1
        elif v in ('DESCRIPTION', 'REFERENCE', 'DEFVAL', 'UNITS', 'TYPE-NOTATION'):
            i = stop(i+1)
        elif v == '::=':
            i += 1
        else:
            i += 1
    return out


def parse_sequence(rhs):
    # rhs = ['SEQUENCE', '{', col, typeexpr..., ',', ...]
    cols, i, n = [], 1, len(rhs)   # skip 'SEQUENCE'
    while i < n and rhs[i] != '{':
        i += 1
    i += 1
    while i < n and rhs[i] != '}':
        if rhs[i] == ',':
            i += 1; continue
        cols.append(rhs[i]); i += 1
        depth = 0
        while i < n:
            v = rhs[i]
            if v == '{': depth += 1
            elif v == '}':
                if depth == 0: break
                depth -= 1
            elif v == ',' and depth == 0:
                break
            i += 1
    return cols


class Mod:
    __slots__ = ('name','filestem','path','imports','oids_raw','objtypes','seqs','tcs',
                 'notifications','identities','oids_resolved','identities_resolved')
    def __init__(self, name, path):
        self.name, self.path = name, path
        self.filestem = os.path.basename(path)[:-3]
        self.imports = {}
        self.oids_raw = {}       # OID name -> raw rhs tokens
        self.objtypes = {}       # name -> dict
        self.seqs = {}
        self.tcs = {}
        self.notifications = set()
        self.identities = {}     # MODULE-IDENTITY name -> raw rhs
        self.oids_resolved = {}
        self.identities_resolved = {}


def find_heads(toks, body):
    """Indices where a new definition starts.  Cisco .my files are lenient
    ASN.1: most definitions lack the trailing ';', so ';' splitting cannot
    be used.  A head is an *identifier* token followed by a definition
    keyword, at brace depth 0 only (a SEQUENCE body may contain columns
    typed 'OBJECT IDENTIFIER', which would otherwise look like heads).
    String tokens never start a definition.  IMPORTS is skipped whole (it
    always ends with ';', and imported names such as 'OBJECT-TYPE' would
    otherwise look like heads).  Clause keywords never start a
    definition."""
    heads, n = [], len(toks)
    depth = 0
    i = body
    while i < n:
        t, v = toks[i]
        if v == '{':
            depth += 1
            i += 1
            continue
        if v == '}':
            depth -= 1
            i += 1
            continue
        if depth != 0 or t != 'id':
            i += 1
            continue
        if v in CLAUSE_KWS:
            i += 1
            continue
        if v == 'IMPORTS':
            j = i + 1
            while j < n and not (toks[j][0] == 'op' and toks[j][1] == ';'):
                j += 1
            heads.append(i)
            i = j + 1
            continue
        if v == 'END':
            heads.append(i)
            i += 1
            continue
        if i + 1 >= n:
            i += 1
            continue
        nt, nv = toks[i + 1]
        if nt != 'id' and nv != '::=':
            i += 1
            continue
        if nv == '::=':
            # 'OBJECT IDENTIFIER ::=' must not head at 'IDENTIFIER'
            if v == 'IDENTIFIER':
                i += 1
                continue
            heads.append(i)
        elif nv in ('OBJECT-TYPE', 'NOTIFICATION-TYPE', 'TRAP-TYPE',
                    'MODULE-IDENTITY', 'OBJECT-IDENTITY',
                    'AGENT-CAPABILITIES', 'MODULE-COMPLIANCE',
                    'OBJECT-GROUP', 'NOTIFICATION-GROUP'):
            heads.append(i)
        elif nv == 'OBJECT' and i + 2 < n and toks[i + 2][1] == 'IDENTIFIER':
            heads.append(i)
        i += 1
    return heads


def parse_imports(mod, st):
    segs = [[]]
    for v in st[1:]:
        if v == 'FROM':
            segs.append([])
        elif v in (',', ';'):
            continue
        else:
            segs[-1].append(v)
    pending = segs[0] if segs else []
    for seg in segs[1:]:
        if not seg:
            continue
        modname = seg[0]
        for nm in pending:
            mod.imports[nm] = modname
        pending = seg[1:]


def parse_module(path):
    raw = open(path, encoding='latin-1').read()
    text = decomment(raw)
    mm = re.search(r'([A-Za-z][A-Za-z0-9-]*)\s+DEFINITIONS\s*::=', text)
    mod = Mod(mm.group(1) if mm else os.path.basename(path)[:-3], path)
    toks = tokenize(text)
    vals = [v for t, v in toks]

    body = 0
    if 'BEGIN' in vals:
        body = vals.index('BEGIN') + 1
    heads = find_heads(toks, body)
    stmts = []
    for k, start in enumerate(heads):
        end = heads[k + 1] if k + 1 < len(heads) else len(vals)
        st = vals[start:end]
        if st and st[-1] == ';':
            st = st[:-1]
        if st:
            stmts.append(st)
    for st in stmts:
        if st[0] == 'IMPORTS':
            parse_imports(mod, st)
            continue
        try:
            j = st.index('::=')
        except ValueError:
            continue
        lhs, rhs = st[:j], st[j+1:]
        if len(lhs) == 3 and lhs[1] == 'OBJECT' and lhs[2] == 'IDENTIFIER':
            mod.oids_raw[lhs[0]] = rhs
        elif len(lhs) >= 2 and lhs[1] in ('OBJECT-TYPE', 'NOTIFICATION-TYPE',
                                          'TRAP-TYPE', 'AGENT-CAPABILITIES',
                                          'MODULE-COMPLIANCE', 'OBJECT-GROUP',
                                          'NOTIFICATION-GROUP'):
            if lhs[1] != 'OBJECT-TYPE':
                mod.notifications.add(lhs[0])
                continue
            o = mod.objtypes.setdefault(lhs[0], {'name': lhs[0], 'module': mod.name,
                                                 'mod': mod})
            o.update(parse_clauses(lhs[2:]))   # clauses precede '::='
            o['oid_raw'] = rhs
            o['kind'] = 'objecttype'
        elif len(lhs) >= 2 and lhs[1] in ('MODULE-IDENTITY', 'OBJECT-IDENTITY'):
            mod.identities[lhs[0]] = rhs
        elif len(lhs) == 1:
            name = lhs[0]
            if rhs and rhs[0] == 'SEQUENCE':
                mod.seqs[name] = parse_sequence(rhs)
            elif rhs and rhs[0] == 'TEXTUAL-CONVENTION':
                mod.tcs[name] = parse_clauses(rhs[1:])
            elif rhs and rhs[0] == 'NOTIFICATION-TYPE':
                mod.notifications.add(name)
    return mod


def lookup_name(mods, mod, name):
    if name == 'iso':
        return (1,)
    if name in mod.imports:
        m = mods.get(mod.imports[name])
        if m:
            if name in m.oids_resolved: return m.oids_resolved[name]
            if name in m.identities_resolved: return m.identities_resolved[name]
            o = m.objtypes.get(name)
            if o and o.get('oid'): return o['oid']
    for m in mods.values():
        if name in m.oids_resolved: return m.oids_resolved[name]
        if name in m.identities_resolved: return m.identities_resolved[name]
        o = m.objtypes.get(name)
        if o and o.get('oid'): return o['oid']
    return None


def resolve_raw(mods, mod, raw):
    if not raw or raw[0] != '{':
        return None
    vals = []
    i = 1
    n = len(raw)
    while i < n:
        v = raw[i]
        if v == '}':
            break
        # SMIv1 relative notation: 'org(3)' contributes just the number;
        # the name is a label for the arc (RFC1155-SMI.my:39 internet).
        if (i + 3 < n and raw[i + 1] == '(' and re.fullmatch(r'-?\d+', raw[i + 2])
                and raw[i + 3] == ')'):
            vals.append(int(raw[i + 2]))
            i += 4
            continue
        if re.fullmatch(r'-?\d+', v):
            vals.append(int(v))
        else:
            r = lookup_name(mods, mod, v)
            if r is None:
                return None
            vals.extend(r)
        i += 1
    return tuple(vals)


def resolve_all(mods):
    """Resolve every raw OID rhs to a tuple: plain OID assignments,
    MODULE-IDENTITYs and OBJECT-TYPE definitions, by fixpoint."""
    for mod in mods.values():
        mod.oids_resolved = {}
        mod.identities_resolved = {}
    pending = {mod.name: {} for mod in mods.values()}   # name -> raw
    for mod in mods.values():
        for name, raw in mod.oids_raw.items():
            pending[mod.name][name] = raw
        for name, raw in mod.identities.items():
            pending[mod.name][name] = raw
        for name, o in mod.objtypes.items():
            pending[mod.name][name] = o['oid_raw']
    progress = True
    while progress:
        progress = False
        for mod in mods.values():
            for name, raw in list(pending[mod.name].items()):
                r = resolve_raw(mods, mod, raw)
                if r is None:
                    continue
                if name in mod.oids_raw:
                    mod.oids_resolved[name] = r
                elif name in mod.identities:
                    mod.identities_resolved[name] = r
                else:
                    mod.objtypes[name]['oid'] = r
                del pending[mod.name][name]
                progress = True
    unresolved = {m.name: sorted(pending[m.name]) for m in mods.values() if pending[m.name]}
    return unresolved


def build_model(mods, prefer=frozenset()):
    """obj_by_name/obj_by_oid with one object per name/OID.  When several
    modules define the same name (cisco-10-mib.my aggregates old MIBs),
    prefer modules referenced by makemibs — those are the ones actually
    compiled into the image."""
    by_name = collections.defaultdict(list)
    for mod in mods.values():
        for name, o in mod.objtypes.items():
            if o.get('oid'):
                by_name[name].append(o)
    obj_by_name = {}
    for name, lst in by_name.items():
        best = lst[0]
        for o in lst:
            if o['mod'].filestem in prefer:
                best = o
                break
        obj_by_name[name] = best
    obj_by_oid = {}
    for name, o in obj_by_name.items():
        if o['oid'] not in obj_by_oid:
            obj_by_oid[o['oid']] = o
    # every OID node (plain assignments, module identities, object types):
    # parents of scalars are OID nodes, not object types
    node_by_oid = {}
    for mod in mods.values():
        for name, oid in list(mod.oids_resolved.items()) + \
                         list(mod.identities_resolved.items()):
            if oid not in node_by_oid:
                node_by_oid[oid] = (name, mod)
    for name, o in obj_by_name.items():
        if o['oid'] not in node_by_oid:
            node_by_oid[o['oid']] = (name, o['mod'])
    # entries: objecttypes whose syntax names a SEQUENCE (table entry or table)
    allseqs = set()
    for mod in mods.values():
        allseqs.update(mod.seqs)
    entries = {}
    for name, o in obj_by_name.items():
        syn = o.get('syntax', '')
        m = re.match(r'^SEQUENCE\s+OF\s+(\w+)$', syn)
        seqname = None
        if m:
            seqname = m.group(1)
        elif syn and re.match(r'^\w+$', syn) and syn in allseqs:
            seqname = syn
        if seqname:
            o['seq'] = seqname
            entries[name] = o
    return obj_by_oid, obj_by_name, entries, node_by_oid


def c_name(name):
    return name.replace('-', '_')


def declare(ctype, name):
    return ctype + name if ctype.endswith('*') else f'{ctype} {name}'


def access(obj):
    return obj.get('maxaccess') or obj.get('access')


# ------------------------------------------------------------------ model

class Mibs:
    """All .my modules, and the families and index numbers derived from them."""

    def __init__(self, sysroot):
        self.sysroot = sysroot
        makemibs = open(f'{sysroot}/makemibs', encoding='latin-1').read()
        prefer = set(re.findall(r'\.\./MIBS/([A-Za-z0-9_.-]+)\.def', makemibs))
        self.stamps = {}
        for m in re.finditer(r'^\.\./([a-z0-9]+)/sr_([a-z0-9_]+)\.stamp:\s*(.+)$',
                             re.sub(r'\\\n\s+', ' ', makemibs), re.M):
            self.stamps[m[1], m[2]] = re.findall(r'\.\./MIBS/([A-Za-z0-9_.-]+)\.def', m[3])
        self.mods, self.types = {}, collections.defaultdict(dict)
        paths = sorted(glob.glob(f'{sysroot}/MIBS/*.my'))
        if not paths:
            sys.exit(f'mibgen: no .my files in {sysroot}/MIBS')
        for path in paths:
            mod = parse_module(path)
            self.mods[mod.filestem] = mod
            self.mods.setdefault(mod.name, mod)
            self.parse_types(mod, decomment(open(path, encoding='latin-1').read()))
        resolve_all(self.mods)
        self.by_oid, self.by_name, self.entries, self.node = build_model(self.mods, prefer)

    def parse_types(self, mod, text):
        """Notification OIDs, and the base type of every type definition."""
        for m in re.finditer(r'^\s*([a-z][\w-]*)\s+NOTIFICATION-TYPE\b.*?::=\s*(\{[^}]*\})',
                             text, re.M | re.S):
            mod.oids_raw.setdefault(m[1], ['{'] + re.findall(r'[\w-]+|[()]', m[2]) + ['}'])
        text = re.sub(r'"[^"]*"', '""', text)
        for m in re.finditer(r'^[ \t]*([A-Z][\w-]*)\s*::=\s*(?:\[[^]]*\]\s*(?:IMPLICIT\s+)?)?'
                             r'(?:TEXTUAL-CONVENTION\b(?:(?!::=).)*?\bSYNTAX\s+)?'
                             r'((?:OCTET\s+STRING|OBJECT\s+IDENTIFIER|[A-Z][\w-]*)(?:\s*\{[^}]*\})?)',
                             text, re.M | re.S):
            if m[2].split()[0] not in ('SEQUENCE', 'BEGIN', 'MACRO', 'TEXTUAL-CONVENTION',
                                       'CHOICE', 'OBJECT-TYPE'):
                self.types[m[1]][mod.filestem] = m[2].strip()

    def expand(self, syntax, mod, depth=0):
        """Follow type definitions to (base type, text with the enumeration)."""
        word = re.match(r'[\w-]+', syntax.strip())[0]
        if word in SMI:
            return word, syntax
        defs = self.types.get(word)
        if not defs or depth > 8:
            sys.exit(f'mibgen: {mod.name}: unknown syntax {syntax!r}')
        source = self.mods.get(mod.imports.get(word, ''))
        if mod.filestem in defs:
            where = mod.filestem
        elif source and source.filestem in defs:
            where = source.filestem
        else:
            where = sorted(defs)[0]
        return self.expand(defs[where], self.mods[where], depth + 1)

    def smi(self, obj):
        return SMI[self.expand(obj['syntax'], obj['mod'])[0]]

    def enums(self, obj):
        m = re.search(r'\{(.*)\}', self.expand(obj['syntax'], obj['mod'])[1], re.S)
        return re.findall(r'([A-Za-z][\w-]*)\s*\(\s*(-?\d+)\s*\)', m[1]) if m else []

    def base_entry(self, entry):
        while entry.get('augments'):
            entry = self.by_name[entry['augments'][0]]
        return entry

    def columns(self, base):
        """(name, module) of the columns of a family: base entry, then AUGMENTS."""
        cols = [(c, base['mod']) for c in base['mod'].seqs[base['seq']]]
        extra = [e for e in self.entries.values()
                 if e.get('augments') and e is not base and self.base_entry(e) is base]
        for e in sorted(extra, key=lambda e: e['oid']):
            cols += [(c, e['mod']) for c in e['mod'].seqs[e['seq']]]
        return cols

    def names(self, mod):
        """name -> OID for everything the module defines."""
        return {**mod.oids_resolved, **mod.identities_resolved,
                **{n: o['oid'] for n, o in mod.objtypes.items() if o.get('oid')}}

    def group_root(self, units, group):
        """Group names ignore case, and '-' equals '_' (wan/sr_frmib.cfg)."""
        def norm(name):
            return name.replace('-', '_').lower()
        queue, seen = list(units), set()
        while queue:
            mod = queue.pop(0)
            if mod is None or mod.name in seen:
                continue
            seen.add(mod.name)
            if group in self.names(mod):
                return self.names(mod)[group]
            queue += [self.mods.get(i) for i in mod.imports.values()]
        for mod in units + list(self.mods.values()):
            for name, oid in self.names(mod).items():
                if norm(name) == norm(group):
                    return oid
        sys.exit(f'mibgen: group {group} not found')

    def stamp(self, dirn, base):
        """Return (modules, families, objects, other named OIDs) of one MIB.
        objects is a list of (family, index, object) in OID order."""
        if (dirn, base) not in self.stamps:
            sys.exit(f'mibgen: {dirn}/sr_{base} is not in makemibs')
        units = [self.mods[m] for m in self.stamps[dirn, base]]
        cfg = open(f'{self.sysroot}/{dirn}/sr_{base}.cfg', encoding='latin-1').read()
        groups = re.findall(r'^\s*-group\s+(\S+)', cfg, re.M)
        roots = {g: self.group_root(units, g) for g in groups}

        def under(oid, more):
            return any(oid[:len(r)] == r and len(oid) >= len(r) + more for r in roots.values())
        objs = sorted((o for u in units for o in u.objtypes.values()
                       if o.get('oid') and under(o['oid'], 1)), key=lambda o: o['oid'])
        named = {n: v for u in units for n, v in self.names(u).items() if under(v, 0)}
        for g, oid in roots.items():
            if c_name(g) not in map(c_name, named):
                named[g] = oid
        scalars = collections.defaultdict(list)
        for u in units:
            for o in u.objtypes.values():
                if o.get('oid') and o['name'] not in self.entries \
                        and self.by_oid.get(o['oid'][:-1], {}).get('name') not in self.entries:
                    scalars[o['oid'][:-1]].append(o)
        families, objects = {}, []
        for o in objs:
            if o['name'] in self.entries:
                continue
            parent = o['oid'][:-1]
            entry = self.by_oid.get(parent)
            if entry and entry['name'] in self.entries:
                table = self.base_entry(self.entries[entry['name']])
                key = table['name']
                if key not in families:
                    families[key] = self.table_family(table)
            else:
                key = parent
                if key not in families:
                    own = [n for u in units for n, v in
                           {**u.oids_resolved, **u.identities_resolved}.items() if v == key]
                    families[key] = {
                        'name': c_name(own[0] if own else self.node[key][0]), 'table': None,
                        'columns': sorted(scalars[key], key=lambda x: x['oid']),
                        'index': [], 'foreign': [], 'writable': False}
            f = families[key]
            f['writable'] |= access(o) in ('read-write', 'write-only', 'read-create')
            objects.append((f, [c['name'] for c in f['columns']].index(o['name']), o))
        return units, families, objects, named

    def table_family(self, table):
        cols = self.columns(table)
        index = [table['mod'].objtypes.get(i) or self.by_name[i]
                 for i in table.get('index') or [] if i not in (',', 'IMPLIED')]
        return {'name': c_name(table['name']), 'table': table,
                'columns': [m.objtypes.get(c) or self.by_name[c] for c, m in cols],
                'index': index,
                'foreign': [o for o in index if o['name'] not in [c for c, _ in cols]],
                'writable': False}


# --------------------------------------------------------------- C output

WALK_TEST = '(OID *incoming, ObjectInfo *object, ObjectSyntax *value,\n' \
            '    doList_t *doHead, doList_t *doCur, ContextInfo *contextInfo)'
DO_ARGS = '(doList_t *doHead, doList_t *doCur, ContextInfo *contextInfo)'


def part_h(walk, named):
    def array(oid):
        return '{ ' + ', '.join(map(str, oid)) + ' }'
    out = [f'#define LN{c_name(o["name"])} {len(o["oid"])}' for _, _, o in walk]
    out += ['', '#ifdef SNMPPART_DECL']
    for _, _, o in walk:
        n = c_name(o['name'])
        out += [f'#ifdef I_{n}', f'const unsigned long ID{n}[] = {array(o["oid"])};', '#endif']
    out += ['#else']
    out += [f'extern const unsigned long ID{c_name(o["name"])}[];' for _, _, o in walk]
    out += ['#endif', '']
    done = {o['name'] for _, _, o in walk}
    for name, oid in sorted(named.items(), key=lambda t: (t[1], t[0])):
        if name not in done:
            n = c_name(name)
            out += [f'#ifdef N_{n}', f'#define LN{n} {len(oid)}',
                    f'static const unsigned long ID{n}[] = {array(oid)};', '#endif']
    return out


def type_h(mibs, units, families):
    structs, protos = [], []
    for f in sorted(families.values(), key=lambda f: f['name']):
        n, cols = f['name'], f['columns'] + f['foreign']
        structs += [f'typedef struct _{n}_t {{']
        structs += [f'    {declare(mibs.smi(o)[1], c_name(o["name"]))};' for o in cols]
        structs += [f'    unsigned char valid[{(len(cols) + 7) // 8}];',
                    f'#ifdef U_{n}', f'    U_{n}', '#endif', f'}} {n}_t;', '']
        for e in mibs.entries.values():
            if f['table'] and e.get('augments') and e['mod'] in units \
                    and mibs.base_entry(e) is f['table']:
                structs += [f'typedef {n}_t {c_name(e["name"])}_t;  /* AUGMENTS {n} */', '']
        args = ', int searchType' if f['table'] else ''
        args += ''.join(', ' + declare(mibs.smi(o)[1], c_name(o['name'])) for o in f['index'])
        protos += [f'extern VarBind *{n}_get(OID *incoming, ObjectInfo *object,\n'
                   '    int searchType, ContextInfo *contextInfo, int serialNum);',
                   f'extern {n}_t *k_{n}_get(int serialNum, ContextInfo *contextInfo,\n'
                   f'    int nominator{args});']
        if f['writable']:
            protos += ['#ifdef SETS', f'extern int {n}_test{WALK_TEST};', '#else',
                       f'#define {n}_test readOnly_test', '#endif',
                       f'extern int {n}_set{DO_ARGS};', f'extern int {n}_undo{DO_ARGS};',
                       f'extern int k_{n}_set({n}_t *data, ContextInfo *contextInfo, int function);',
                       f'extern int k_{n}_test(ObjectInfo *object, ObjectSyntax *value,\n'
                       '    doList_t *dp, ContextInfo *contextInfo);',
                       f'extern int k_{n}_ready(ObjectInfo *object, ObjectSyntax *value,\n'
                       '    doList_t *doHead, doList_t *dp);',
                       f'extern int k_{n}_set_defaults(doList_t *dp);']
    return structs + protos


def test_name(family, obj):
    return 'readOnly_test' if access(obj) == 'read-only' else family['name'] + '_test'


def oid_c(mibs, base, walk):
    out = ['#include "master.h"', '#define SNMPPART_DECL', f'#include "sr_{base}.h"',
           '#undef SNMPPART_DECL', '', '#ifndef LIGHT',
           '#error "the generated table has no oidname field: build with LIGHT"', '#endif', '',
           f'const ObjectInfo {base}_OidList[] = {{']
    for f, _, o in walk:
        n = c_name(o['name'])
        out += [f'#ifdef I_{n}',
                f'    {{ {{LN{n}, (unsigned long *) ID{n}}}, {mibs.smi(o)[0]:#04x}, '
                f'{STATUS[access(o)]:#04x}, I_{n}, 0,',
                f'      {f["name"]}_get, {test_name(f, o)} }},', '#endif']
    return out + ['};', '', f'const uint {base}_OidListNum =',
                  f'    sizeof({base}_OidList) / sizeof({base}_OidList[0]);']


def generate(mibs, dirn, base):
    """file name -> text"""
    units, families, objects, named = mibs.stamp(dirn, base)
    walk = [x for x in objects if access(x[2]) in STATUS]
    note = f'generated by tools/mibgen.py from {", ".join(u.filestem + ".my" for u in units)}.'
    files = {}

    def header(suffix, lines):
        name, guard = f'sr_{base}{suffix}.h', f'_sr_{base}{suffix}_h_'
        files[name] = f'/* {name}: {note}\n   Do not edit. */\n#ifndef {guard}\n#define {guard}\n\n' \
            + '\n'.join(lines) + f'\n\n#endif  /* {guard} */\n'
    header('defs', [f'#define D_{c_name(o["name"])}_{c_name(e)} {v}'
                    for _, _, o in objects for e, v in mibs.enums(o)])
    supp = [f'#define I_{c_name(o["name"])} {i}' for _, i, o in objects]
    for f in families.values():
        supp += [f'#define I_{f["name"]}Index_{c_name(o["name"])} {len(f["columns"]) + i}'
                 for i, o in enumerate(f['foreign'])]
    header('supp', supp)
    header('part', part_h(walk, named))
    header('type', type_h(mibs, units, families))
    if walk:
        files[f'sr_{base}oid.c'] = f'/* sr_{base}oid.c: {note}\n   Do not edit. */\n' \
            + '\n'.join(oid_c(mibs, base, walk)) + '\n'
    return files


# ------------------------------------------------------------ image check

def image_tables(data):
    """Find the object tables: 20-byte entries, then a word with their number.
    Yields (file offset, [(OID, type/status/index/priority word, get, test)])."""
    def entry(off):
        if off + 20 > len(data):
            return None
        length, ptr, packed, get, test = struct.unpack_from('>5I', data, off)
        at = ptr - IMAGE_BASE
        if not 1 <= length <= 32 or not 0 <= at < len(data) - 4 * length \
                or not 0 <= get - IMAGE_BASE < len(data) or not 0 <= test - IMAGE_BASE < len(data):
            return None
        oid = struct.unpack_from(f'>{length}I', data, at)
        return (oid, packed, get, test) if oid[0] in (1, 2) and max(oid) < 1 << 31 else None
    off = 0
    while off < len(data) - 24:
        rows, end = [], off
        while (e := entry(end)) and len(rows) <= 400:
            rows.append(e)
            end += 20
        if rows and end + 4 <= len(data) and struct.unpack_from('>I', data, end)[0] == len(rows) \
                and all(a[0] < b[0] for a, b in zip(rows, rows[1:])):
            yield off, rows
            off = end + 4
        else:
            off += 4


def check_image(mibs, path, wanted):
    """Compare every object of the image with the model."""
    tables = {rows[0][0]: (off, rows) for off, rows in image_tables(open(path, 'rb').read())}
    matched = missing = extra = differ = 0
    used = set()
    for dirn, base in wanted:
        _, _, objects, _ = mibs.stamp(dirn, base)
        # Cisco's own header removes unsupported objects, and SETS, from the table
        own = open(f'{mibs.sysroot}/{dirn}/sr_{base}.h', encoding='latin-1').read()
        removed = set(re.findall(r'^\s*#\s*undef\s+I_(\w+)', own, re.M))
        sets = not re.search(r'^\s*#\s*undef\s+SETS\b', own, re.M)
        model = {o['oid']: (f, i, o) for f, i, o in objects
                 if access(o) in STATUS and c_name(o['name']) not in removed}
        best = max(tables, key=lambda k: len(model.keys() & {r[0] for r in tables[k][1]}))
        off, rows = tables[best]
        if not model.keys() & {r[0] for r in rows}:
            print(f'{dirn}/sr_{base}: no table in the image')
            continue
        used.add(best)
        errors, addresses = [], {}
        for oid, packed, get, test in rows:
            if oid not in model:
                missing += 1
                errors.append('missing ' + '.'.join(map(str, oid)))
                continue
            f, i, o = model.pop(oid)
            want = mibs.smi(o)[0] << 24 | STATUS[access(o)] << 16 | i << 8
            tname = test_name(f, o) if sets else 'readOnly_test'
            bad = []
            if packed != want:
                bad.append(f'type/status/index {packed:#010x}, expected {want:#010x}')
            if addresses.setdefault(f['name'] + '_get', get) != get:
                bad.append('get function differs within the family')
            if tname == 'readOnly_test' and test != READ_ONLY_TEST:
                bad.append(f'test function {test:#x} is not readOnly_test')
            if addresses.setdefault(tname, test) != test:
                bad.append('test function differs within the family')
            differ += bool(bad)
            matched += not bad
            errors += [f'{o["name"]}: {b}' for b in bad]
        extra += len(model)
        errors += [f'extra {o["name"]}' for _, _, o in model.values()]
        print(f'{"FAIL" if errors else "PASS"} {dirn}/sr_{base}: {len(rows)} objects '
              f'at {off + IMAGE_BASE:#x}')
        for e in errors:
            print('    ' + e)
    lost = len(tables) - len(used)
    print(f'{len(used)} of {len(tables)} tables; {matched} objects matched, {differ} differ, '
          f'{missing} missing, {extra} extra')
    return not (lost or differ or missing or extra or not matched)


def main():
    p = argparse.ArgumentParser(description='Generate the MIB object files of IOS 11.2.')
    p.add_argument('--sysroot', required=True)
    p.add_argument('--stamp')
    p.add_argument('--out')
    p.add_argument('--stamps')
    p.add_argument('--tree')
    p.add_argument('--check-image', action='store_true')
    p.add_argument('--image')
    a = p.parse_args()
    default = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'mibgen-stamps-c2500.txt')
    mibs = Mibs(a.sysroot)
    if a.stamp:
        wanted = [tuple(a.stamp.split('/'))]
    elif a.stamps == 'all':
        wanted = sorted(mibs.stamps)
    elif a.stamps or a.check_image:
        wanted = [tuple(l.split()) for l in open(a.stamps or default) if l.strip()]
    else:
        p.error('give --stamp, --stamps or --check-image')
    if a.check_image:
        if not a.image:
            p.error('--check-image needs --image')
        sys.exit(0 if check_image(mibs, a.image, wanted) else 1)
    if not (a.out if a.stamp else a.tree):
        p.error('--stamp needs --out, --stamps needs --tree')
    count = 0
    for dirn, base in wanted:
        where = a.out if a.stamp else f'{a.tree}/sys/{dirn}'
        os.makedirs(where, exist_ok=True)
        for name, text in generate(mibs, dirn, base).items():
            with open(f'{where}/{name}', 'w') as out:
                out.write(text)
            count += 1
    print(f'{len(wanted)} MIBs, {count} files')


if __name__ == '__main__':
    main()
