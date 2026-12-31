# mnc: register caching for lifted SPU C with real data flow (spu_lifter.py --gpr-flow).
#
# mnc_gpr_locals.py copies every register a function names into a C local on entry, writes back
# what may have changed at every exit and call, and copies everything in again after a call. That is
# right for functions the size of a branch target. For a whole function (--merge-chunks) it is
# not: one that names 90 registers paid 90 loads each time it was entered and after every call,
# for a path that needed five of them. The merged lift of a render job ran 12% slower than the
# unmerged one because of it.
#
# This pass keeps the same locals and the same rules for what may see ctx->gpr, but places each
# copy where data flow says it is needed:
#   - A register is loaded only on paths that go on to use it, as late as possible, never twice
#     on a path, and in front of a loop rather than in it (lazy code motion, in the edge form of
#     Drechsler and Stadel).
#   - At a call only the registers the called function, or anything it can reach, names are
#     written back, and only those it may change are loaded again. A call through a pointer can
#     reach anything, so it counts as naming all of them.
#   - An exit writes back every register that may have changed since it was last in the context.
#
# A register whose local is newer than the context is "dirty". The one dangerous mistake would be
# to load over a dirty local, so where two paths meet and a register is dirty on one of them and
# still needed, the other path loads it there and then: after a join a needed dirty register is
# always valid. _verify() walks the finished function once more, copy by copy, and raises if any
# register is read or written back without being valid, or loaded while it may be dirty.
import re

import mnc_gpr_locals as base

ALL = (1 << 128) - 1
LOCAL = re.compile(r"\bgpr(\d+)\b")
LOCAL_SET = re.compile(r"\bgpr(\d+)\s*=(?!=)")
FUNC_NAME = re.compile(r"^(?:static\s+)?void\s+(\w+)\(spu_context\*\s*ctx\)\s*\{\s*$")
CASE_GOTO = re.compile(r"(case\s+\w+\s*:\s*)goto\s+(loc_[0-9A-Fa-f]+)\s*;")
IF_GOTO = re.compile(r"^(\s*if\s*\(.*\)\s*)goto\s+(loc_[0-9A-Fa-f]+)\s*;\s*$")
LIFTED = re.compile(r"\b(\w*spu_func_[0-9A-Fa-f]{8})\b")
# calls that take ctx, do not touch ctx->gpr by themselves, and only go on with functions that
# are named at the same place
BOOKKEEPING = {"spu_drain_call", "spu_img_restore", "SPU_DIRECT", "SPU_GROUP_ENTER", "SPU_RET",
               "SPU_RET_REG", "spu_stop"}


class Unsupported(Exception):
    """A statement shape this pass does not know; the function gets the plain pass instead."""


def _bits(numbers):
    mask = 0
    for n in numbers:
        mask |= 1 << int(n)
    return mask


def _regs(mask):
    n = 0
    while mask:
        if mask & 1:
            yield n
        mask >>= 1
        n += 1


def _summaries(functions, opaque):
    """name -> (registers the function or anything it reaches names, registers it may change).
    functions: name -> body lines before any rewriting. opaque: names that count as everything
    (they call host code that may use any register)."""
    named, changed, reaches = {}, {}, {}
    for name, body in functions.items():
        text = "\n".join(body)
        named[name] = _bits(base.GPR_REF.findall(text)) | 3     # the link register and the stack pointer
        changed[name] = _bits(base.GPR_WRITE.findall(text))
        reaches[name] = {n for n in LIFTED.findall(text) if n != name}
        calls = {m.group(1) for m in base.CALL.finditer(text)}
        unknown = {c for c in calls if c not in base.SAFE_CALLS and c not in BOOKKEEPING and c not in functions}
        if name in opaque or unknown or "spu_indirect_branch" in text or "SPU_RET_REG" in text:
            named[name] = changed[name] = ALL
    again = True
    while again:
        again = False
        for name in functions:
            n, c = named[name], changed[name]
            for other in reaches[name]:
                n |= named.get(other, ALL)
                c |= changed.get(other, ALL)
            if n != named[name] or c != changed[name]:
                named[name], changed[name] = n, c
                again = True
    return {name: (named[name], changed[name]) for name in functions}


class _Node:
    """One line, or for "if (...) { leaves the function }" the condition and the arm apart.
    uses: registers read before the node changes them (write-backs are added later). sets: changed
    by it. names, clobbers: what the function it calls may see and may change. leaves: control
    does not come back from it."""
    __slots__ = ("line", "arm", "label", "uses", "sets", "names", "clobbers", "calls", "leaves", "nexts")

    def __init__(self, line):
        self.line, self.arm, self.label = line, False, None
        self.uses = self.sets = self.names = self.clobbers = 0
        self.calls = self.leaves = False
        self.nexts = []                 # (node, how): "fall", "goto", "case:<label>" or "arm"


def _reads_and_sets(text):
    sets = _bits(LOCAL_SET.findall(text))
    reads = _bits(LOCAL.findall(LOCAL_SET.sub("=", text)))
    return reads, sets


def _nodes(news, ats, summaries):
    """The function's flow graph. Node 0 is the entry."""
    nodes = [_Node(-1)]
    first_of_line = {}
    pending = []                        # (node, label, how)
    for i, new in enumerate(news):
        node = _Node(i)
        first_of_line[i] = len(nodes)
        nodes.append(node)
        label = base.LABEL.match(new)
        if label:
            node.label = label.group(1)
            node.nexts.append((i + 1, "fall"))
            continue
        conditional = new.lstrip().startswith("if")
        at = ats[i]
        if at < 0:
            reads, sets = _reads_and_sets(new)
            node.uses, node.sets = reads, sets
            targets = base.GOTO.findall(new)
            if base.PLAIN_GOTO.match(new):
                pending.append((node, targets[0], "goto"))
            elif "switch (" in new:
                for match in CASE_GOTO.finditer(new):
                    pending.append((node, match.group(2), "case:" + match.group(2)))
                if len(CASE_GOTO.findall(new)) != len(targets):
                    raise Unsupported(new)
                node.nexts.append((i + 1, "fall"))
            elif targets:
                if len(targets) != 1 or not IF_GOTO.match(new) or sets:
                    raise Unsupported(new)
                pending.append((node, targets[0], "goto"))
                node.nexts.append((i + 1, "fall"))
            else:
                if conditional:
                    node.uses |= sets   # it may keep its old value, so that has to be there
                node.nexts.append((i + 1, "fall"))
            continue
        head, tail = new[:at], new[at:]
        if base.GOTO.search(new):
            raise Unsupported(new)
        reads, sets = _reads_and_sets(head)
        tail_reads, tail_sets = _reads_and_sets(tail)
        if tail_sets:
            raise Unsupported(new)
        if base.TERMINAL.search(tail):
            if conditional:
                if sets or "{" not in head or not tail.rstrip().endswith("}"):
                    raise Unsupported(new)
                node.uses = reads
                arm = _Node(i)
                arm.arm = arm.leaves = True
                arm.uses = tail_reads
                node.nexts.append((len(nodes), "arm"))
                nodes.append(arm)
                node.nexts.append((i + 1, "fall"))
            else:
                node.uses = reads | (tail_reads & ~sets)
                node.sets = sets
                node.leaves = True
            continue
        if conditional:
            raise Unsupported(new)
        node.uses = reads | (tail_reads & ~sets)
        node.sets = sets
        node.calls = True
        callees = LIFTED.findall(tail)
        if len(callees) == 1 and callees[0] in summaries and "spu_indirect_branch" not in tail:
            node.names, node.clobbers = summaries[callees[0]]
        else:
            node.names = node.clobbers = ALL
        node.nexts.append((i + 1, "fall"))
    end = _Node(len(news))              # falling off the end
    end.leaves = True
    first_of_line[len(news)] = len(nodes)
    nodes.append(end)
    for node in nodes:
        node.nexts = [(n if how == "arm" else first_of_line[n], how) for n, how in node.nexts]
    nodes[0].nexts = [(first_of_line[0], "fall")]
    labels = {node.label: k for k, node in enumerate(nodes) if node.label}
    for node, label, how in pending:
        if label not in labels:
            raise Unsupported("goto " + label)
        node.nexts.append((labels[label], how))
    return nodes


def _place(nodes):
    """Where to copy. Returns (writes, here, edges): the registers each node writes back, those it
    loads in front of itself, and {(node, position in its nexts): registers} loaded on the way."""
    count = len(nodes)
    preds = [[] for _ in range(count)]
    for k, node in enumerate(nodes):
        for position, (n, _how) in enumerate(node.nexts):
            preds[n].append((k, position))
    alive = [False] * count
    stack = [0]
    while stack:
        k = stack.pop()
        if not alive[k]:
            alive[k] = True
            stack.extend(n for n, _how in nodes[k].nexts)
    order = [k for k in range(count) if alive[k]]
    preds = [[(p, position) for p, position in ps if alive[p]] for ps in preds]

    # may be dirty, forward
    dirty_in = [0] * count
    work = [0]
    first = [True] * count
    while work:
        k = work.pop()
        node = nodes[k]
        out = dirty_in[k] | node.sets
        if node.calls:
            out &= ~node.names & ~node.clobbers
        for n, _how in node.nexts:
            if first[n] or out & ~dirty_in[n]:
                first[n] = False
                dirty_in[n] |= out
                work.append(n)
    writes = [0] * count
    uses = [0] * count
    for k in order:
        node = nodes[k]
        dirty = dirty_in[k] | node.sets
        if node.leaves:
            writes[k] = dirty
        elif node.calls:
            writes[k] = dirty & (node.names | node.clobbers)
        uses[k] = node.uses | (writes[k] & ~node.sets)
    changes = [nodes[k].sets | nodes[k].clobbers for k in range(count)]

    # live, backward
    live_in = [0] * count
    work = list(order)
    queued = set(work)
    while work:
        k = work.pop()
        queued.discard(k)
        out = 0
        for n, _how in nodes[k].nexts:
            out |= live_in[n]
        value = uses[k] | (out & ~changes[k])
        if value != live_in[k]:
            live_in[k] = value
            for p, _position in preds[k]:
                if p not in queued:
                    queued.add(p)
                    work.append(p)
    # where paths meet, a register that may be dirty and is still needed has to be valid
    for k in order:
        if len(preds[k]) > 1:
            uses[k] |= dirty_in[k] & live_in[k]

    # needed on every path from here, backward; valid on every path to here, forward
    need_in, need_out = [ALL] * count, [ALL] * count
    again = True
    while again:
        again = False
        for k in reversed(order):
            out = ALL if nodes[k].nexts else 0
            for n, _how in nodes[k].nexts:
                out &= need_in[n]
            value = (uses[k] | (out & ~changes[k])) & live_in[k]   # a loop without an exit needs nothing
            if out != need_out[k] or value != need_in[k]:
                need_out[k], need_in[k] = out, value
                again = True
    valid_out = [ALL] * count
    valid_out[0] = 0
    again = True
    while again:
        again = False
        for k in order:
            if k == 0:
                continue
            value = ALL
            for p, _position in preds[k]:
                value &= valid_out[p]
            value = ((value | uses[k]) & ~nodes[k].clobbers) | (nodes[k].sets & ~nodes[k].clobbers)
            if value != valid_out[k]:
                valid_out[k] = value
                again = True

    def earliest(p, n):
        if p == 0:
            return need_in[n]
        return need_in[n] & ~valid_out[p] & (changes[p] | ~need_out[p]) & ALL

    later_in = [ALL] * count
    later_in[0] = 0

    def later(p, n):
        return earliest(p, n) | (later_in[p] & ~uses[p])

    again = True
    while again:
        again = False
        for k in order:
            if k == 0:
                continue
            value = ALL
            for p, _position in preds[k]:
                value &= later(p, k)
            if value != later_in[k]:
                later_in[k] = value
                again = True
    here = [uses[k] & later_in[k] if alive[k] and k else 0 for k in range(count)]
    edges = {}
    for k in order:
        for p, position in preds[k]:
            load = later(p, k) & ~later_in[k]
            if load:
                edges[(p, position)] = load
    _verify(nodes, order, preds, writes, here, edges)
    return writes, here, edges


def _verify(nodes, order, preds, writes, here, edges):
    """Raises unless every copy is safe: see the top of the file."""
    count = len(nodes)
    valid, dirty = [ALL] * count, [0] * count
    valid[0] = 0

    def leave(k, check):
        node = nodes[k]
        v, d = valid[k], dirty[k]
        if check and here[k] & d:
            raise AssertionError("line %d: load over a changed register" % node.line)
        v |= here[k]
        if check and node.uses & ~v:
            raise AssertionError("line %d: read of a register that is not there" % node.line)
        v |= node.sets
        d |= node.sets
        if check and writes[k] & ~v:
            raise AssertionError("line %d: write-back of a register that is not there" % node.line)
        d &= ~writes[k]
        if check and node.leaves and d:
            raise AssertionError("line %d: left with a changed register" % node.line)
        if check and node.calls and d & (node.names | node.clobbers):
            raise AssertionError("line %d: call that cannot see a changed register" % node.line)
        return v & ~node.clobbers, d

    again = True
    while again:
        again = False
        for k in order:
            if k == 0:
                continue
            v, d = ALL, 0
            for p, position in preds[k]:
                pv, pd = leave(p, False)
                v &= pv | edges.get((p, position), 0)
                d |= pd
            if v != valid[k] or d != dirty[k]:
                valid[k], dirty[k] = v, d
                again = True
    for k in order:
        _v, d = leave(k, True)
        for position in range(len(nodes[k].nexts)):
            if edges.get((k, position), 0) & d:
                raise AssertionError("line %d: load over a changed register on the way out" % nodes[k].line)


def _loads(mask):
    return " ".join("gpr%d = SPU_REG_GET(ctx->gpr[%d]);" % (n, n) for n in _regs(mask))


def _stores(mask):
    return " ".join("SPU_REG_PUT(ctx->gpr[%d], gpr%d);" % (n, n) for n in _regs(mask))


def _rewrite_function(lines, summaries):
    body = lines[1:-1]
    used = sorted({int(n) for n in base.GPR_REF.findall("\n".join(body))})
    if not used:
        return lines
    news, ats = [], []
    for line in body:
        new = base._localize(line)
        pos = base._first_trigger(new)
        news.append(new)
        ats.append(base._statement_start(new, pos) if pos >= 0 else -1)
    nodes = _nodes(news, ats, summaries)
    writes, here, edges = _place(nodes)

    front, middle, behind, jumps = {}, {}, {}, {}      # line -> text; jumps: (line, how) -> text
    for k, node in enumerate(nodes):
        load, store = _loads(here[k]), _stores(writes[k])
        if node.arm:
            middle[node.line] = " ".join(t for t in (middle.get(node.line, ""), load, store) if t)
        else:
            if load:
                if node.label:                         # a jump to the label has to pass the load
                    behind[node.line] = load
                else:
                    front[node.line] = load
            if store:
                middle[node.line] = store
        for position, (_n, how) in enumerate(node.nexts):
            load = _loads(edges.get((k, position), 0))
            if not load:
                continue
            if how == "fall":
                behind[node.line] = " ".join(t for t in (behind.get(node.line, ""), load) if t)
            elif how == "arm":
                middle[node.line] = " ".join(t for t in (load, middle.get(node.line, "")) if t)
            else:
                jumps[(node.line, how)] = load

    # an arm comes after its condition in nodes, and its own text must follow the edge's
    out = [lines[0], "\t/* mnc: --gpr-flow register cache */",
           "\t" + " ".join("spu_reg gpr%d;" % n for n in used)]
    if -1 in behind:
        out.append("\t" + behind[-1])
    for i, new in enumerate(news):
        if i in front:
            out.append("\t" + front[i])
        if i in middle and ats[i] >= 0:
            at = ats[i]
            new = new[:at] + " " + middle[i] + " " + new[at:].lstrip()
        for (line, how), load in jumps.items():
            if line != i:
                continue
            if how == "goto":
                match = IF_GOTO.match(new)
                if match:
                    new = match.group(1) + "{ " + load + " goto " + match.group(2) + "; }"
                else:
                    new = re.sub(r"\bgoto\b", lambda _m: load + " goto", new, count=1)
            else:
                target = how[len("case:"):]
                new = re.sub(r"(case\s+\w+\s*:\s*)goto\s+" + target + r"\s*;",
                             lambda m: m.group(1) + "{ " + load + " goto " + target + "; }", new, count=1)
        out.append(new)
        if i in behind:
            out.append("\t" + behind[i])
    if len(news) in front:
        out.append("\t" + front[len(news)])
    if len(news) in middle:
        out.append("\t" + middle[len(news)])
    out.append(lines[-1])
    return out


def rewrite_source(src, opaque=()):
    """Applies the pass to every lifted function of a generated source file. opaque: addresses of
    functions that may hand their registers to host code (--native-entry, --native-exit)."""
    lines = src.split("\n")
    spans, functions, i = [], {}, 0
    while i < len(lines):
        head = FUNC_NAME.match(lines[i])
        if head:
            j = i + 1
            while j < len(lines) and lines[j] != "}":
                j += 1
            if j < len(lines):
                spans.append((i, j, head.group(1)))
                functions[head.group(1)] = lines[i + 1:j]
                i = j
        i += 1
    hidden = {n for n in functions if n.endswith(tuple("%08X" % a for a in opaque))} if opaque else set()
    summaries = _summaries(functions, hidden)
    out, last, plain = [], 0, 0
    for start, end, _name in spans:
        out.extend(lines[last:start])
        try:
            out.extend(_rewrite_function(lines[start:end + 1], summaries))
        except Unsupported:
            plain += 1
            out.extend(base._rewrite_function(lines[start:end + 1]))
        last = end + 1
    out.extend(lines[last:])
    known = sum(1 for n, c in summaries.values() if n != ALL)
    print("  register flow: %d function(s), %d of them with known register use, %d left to the plain pass"
          % (len(spans), known, plain))
    return "\n".join(out)
