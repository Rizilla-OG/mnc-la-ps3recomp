# mnc: register caching pass for lifted SPU C (spu_lifter.py --gpr-locals).
#
# The lifter emits every SPU register access as ctx->gpr[N]. Those are union members, which
# compilers treat as able to alias any store, so every local-store write (a byte store into
# ctx->ls) forces each live register back to memory and every later use to reload. In tight
# DSP loops that memory traffic costs more than the arithmetic.
#
# This pass rewrites each lifted function to hold the registers it touches in C locals:
#   - on entry, every register the function names is copied into a local (gprN),
#   - before anything that can read or write ctx->gpr from outside the function (a call to
#     another lifted function, SPU_DIRECT/SPU_RET dispatch, stop, the drain/restore helpers,
#     a bare return, falling off the end), every register that may have been assigned on the
#     way there is written back (_dirty_sets: a function entered often for a short path, a
#     DSP plugin called once per voice, would otherwise spend its time storing the registers
#     of paths it did not take),
#   - after a non-terminal call of that kind, every register is reloaded (the callee may have
#     changed them), except the one the statement itself assigns.
# Local-store reads/writes and the channel helpers (spu_rdch/spu_wrch/spu_rchcnt) only touch
# LS and channel state, not registers, so they need no write-back.
#
# The locals are vectors (spu_reg, spu_helpers.h), not u128. u128 is a union of integer arrays,
# and the x86-64 calling convention passes one as two 64-bit integers even to an inlined
# helper. A local of that type is then only ever read and written as two halves, so the
# compiler keeps it as two integers wherever two paths meet (the head of every loop, the end
# of every if), and moves each register out of a vector register and back around the join.
# With a vector local the only accesses are whole-register loads and stores:
#   - a read is spu_reg_u(gprN) (the u128 a helper wants), or spu_reg_w0 / spu_reg_h0 for the
#     preferred word and halfword that branch conditions and addresses use,
#   - a write is gprN = spu_reg_x(helper(...)),
#   - the copies to and from the context are SPU_REG_GET / SPU_REG_PUT.
import re

GPR_REF = re.compile(r"ctx->gpr\[(\d+)\]")
GPR_WRITE = re.compile(r"ctx->gpr\[(\d+)\]\s*=(?!=)")
FUNC_HEAD = re.compile(r"^(?:static\s+)?void\s+\w+\(spu_context\*\s*ctx\)\s*\{\s*$")
CALL = re.compile(r"\b([A-Za-z_]\w*)\s*\(\s*ctx\s*[,)]")   # ctx passed as a whole argument
# helpers that never touch ctx->gpr
SAFE_CALLS = {"spu_ls_read128", "spu_ls_write128", "spu_rdch", "spu_wrch", "spu_rchcnt"}
TERMINAL = re.compile(r"\breturn\b|SPU_DIRECT\s*\(|SPU_RET\s*\(")
GPR_W0 = re.compile(r"ctx->gpr\[(\d+)\]\._u32\[0\]")
GPR_H0 = re.compile(r"ctx->gpr\[(\d+)\]\._u16\[0\]")


def _close_paren(line, pos):
    """Offset just past the ')' matching the '(' at pos, or -1."""
    depth = 0
    for i in range(pos, len(line)):
        if line[i] == "(":
            depth += 1
        elif line[i] == ")":
            depth -= 1
            if depth == 0:
                return i + 1
    return -1


def _localize(line):
    """One statement line with every register access turned into its vector-local form.
    The lifter only ever assigns a whole register, from one helper call; anything else is
    left as a read."""
    # writes first, right to left so earlier offsets stay valid
    for m in reversed(list(GPR_WRITE.finditer(line))):
        call = re.match(r"\s*[A-Za-z_]\w*\s*\(", line[m.end():])
        if not call:
            raise ValueError("register write that is not a helper call: " + line.strip())
        open_at = m.end() + call.end() - 1
        close = _close_paren(line, open_at)
        if close < 0:
            raise ValueError("unbalanced register write: " + line.strip())
        line = (line[:m.start()] + "\0W" + m.group(1) + " = spu_reg_x(" + line[m.end():close].lstrip()
                + ")" + line[close:])
    line = GPR_W0.sub(lambda m: "spu_reg_w0(gpr" + m.group(1) + ")", line)
    line = GPR_H0.sub(lambda m: "spu_reg_h0(gpr" + m.group(1) + ")", line)
    line = GPR_REF.sub(lambda m: "spu_reg_u(gpr" + m.group(1) + ")", line)
    return re.sub("\0W(\\d+)", lambda m: "gpr" + m.group(1), line)


def _first_trigger(line):
    """Offset of the first thing in the statement that can reach ctx->gpr from outside this
    function (a non-safe call taking ctx, or a return), or -1."""
    best = -1
    for m in CALL.finditer(line):
        if m.group(1) not in SAFE_CALLS:
            best = m.start()
            break
    r = re.search(r"\breturn\b", line)
    if r and (best < 0 or r.start() < best):
        best = r.start()
    return best


def _statement_start(line, pos):
    """Start of the C statement holding offset pos: just after the nearest ';', '{' or '}'
    before it at parenthesis depth zero (so the write-back never lands inside an expression
    or an if condition)."""
    depth = 0
    for i in range(pos - 1, -1, -1):
        c = line[i]
        if c == ")":
            depth += 1
        elif c == "(":
            # an unmatched '(' means the call sits inside an expression (the spu_reg_x
            # around a register write): keep going to the start of that statement
            if depth > 0:
                depth -= 1
        elif depth == 0 and c in ";{}":
            return i + 1
    return len(line) - len(line.lstrip())


LOCAL_WRITE = re.compile(r"\bgpr(\d+)\s*=(?!=)")
LABEL = re.compile(r"^(loc_[0-9A-Fa-f]+):\s*$")
GOTO = re.compile(r"\bgoto\s+(loc_[0-9A-Fa-f]+)\s*;")
PLAIN_GOTO = re.compile(r"^\s*goto\s+loc_[0-9A-Fa-f]+\s*;\s*$")


def _dirty_sets(steps):
    """For each line, the registers that may have been written since the locals last matched
    the context (on entry, and after each reload) on some path that reaches the line: only
    those need writing back there. A forward may-define analysis over the lines.

    steps: one (label, targets, falls, before, after, kind) per line. targets are the labels
    its gotos name; falls says control can reach the next line; before and after are the
    registers the line assigns ahead of and behind its write-back point; kind is "plain",
    "exit" (a write-back and then out of the function, perhaps under a condition), "call"
    (a write-back, a call, a reload of every register) or "maybe-call" (the same under a
    condition).
    Every doubt is settled toward more paths, which only makes a set larger: writing back a
    register that was not written stores the value the context already holds."""
    index = {s[0]: i for i, s in enumerate(steps) if s[0]}
    count = len(steps)
    reach = [set() for _ in range(count + 1)]     # reach[count]: falling off the end
    seen = [False] * (count + 1)
    seen[0] = True
    work = [0]
    while work:
        i = work.pop()
        if i >= count:
            continue
        _label, targets, falls, before, after, kind = steps[i]
        if kind == "call":
            leave = set(after)                    # all the rest was written back and reloaded
        elif kind == "maybe-call":
            leave = reach[i] | before | after     # the call may not have happened
        else:
            leave = reach[i] | before | after
        nexts = [index[t] for t in targets if t in index]
        if falls:
            nexts.append(i + 1)
        for j in nexts:
            if not seen[j] or not leave <= reach[j]:
                seen[j] = True
                reach[j] |= leave
                work.append(j)
    return reach


def _rewrite_function(lines):
    body = lines[1:-1]
    text = "\n".join(body)
    used = sorted({int(n) for n in GPR_REF.findall(text)})
    if not used:
        return lines

    def flush(regs):
        return " ".join("SPU_REG_PUT(ctx->gpr[%d], gpr%d);" % (n, n) for n in sorted(regs))

    def reload(skip):
        return " ".join("gpr%d = SPU_REG_GET(ctx->gpr[%d]);" % (n, n) for n in used if n not in skip)

    # pass 1: every line in its local form, and what the analysis needs to know about it
    news, ats, steps = [], [], []
    for line in body:
        new = _localize(line)
        pos = _first_trigger(new)
        label = LABEL.match(new)
        targets = GOTO.findall(new)
        if pos < 0:
            writes = {int(n) for n in LOCAL_WRITE.findall(new)}
            steps.append((label.group(1) if label else None, targets,
                          not PLAIN_GOTO.match(new), writes, set(), "plain"))
            news.append(new)
            ats.append(-1)
            continue
        # write back right before the statement that holds the call, so assignments earlier
        # on the same line (the link register set for a call) are included
        at = _statement_start(new, pos)
        before = {int(n) for n in LOCAL_WRITE.findall(new[:at])}
        after = {int(n) for n in LOCAL_WRITE.findall(new[at:])}
        terminal = bool(TERMINAL.search(new[at:]))
        # an exit that is the whole line and under no condition ends the path
        falls = not (terminal and not new.lstrip().startswith("if"))
        if terminal:
            kind = "exit"
        elif new.lstrip().startswith("if"):
            kind = "maybe-call"                   # a call under a condition
        else:
            kind = "call"
        steps.append((None, targets, falls, before, after, kind))
        news.append(new)
        ats.append(at)
    reach = _dirty_sets(steps)

    out = [lines[0]]
    out.append("\t/* mnc: --gpr-locals register cache */")
    out.append("\t" + " ".join("spu_reg gpr%d = SPU_REG_GET(ctx->gpr[%d]);" % (n, n) for n in used))
    for i, new in enumerate(news):
        at = ats[i]
        if at < 0:
            out.append(new)
            continue
        dirty = flush(reach[i] | steps[i][3])
        if dirty:
            if at < len(new) and new[at] != " ":
                insert = " " + dirty + " "
            else:
                insert = " " + dirty
            new = new[:at] + insert + new[at:]
        if steps[i][5] == "exit":
            out.append(new)
            continue
        # registers assigned straight from a call's result keep that result
        skip = {int(n) for n in re.findall(r"gpr(\d+)\s*=\s*spu_reg_x\(\s*[A-Za-z_]\w*\s*\(\s*ctx\s*[,)]", new)}
        stripped = new.rstrip()
        if stripped.lstrip().startswith("if") and stripped.endswith("}"):
            out.append(stripped[:-1] + reload(skip) + " }")
        else:
            out.append(stripped + " " + reload(skip))
    out.append("\t" + flush(reach[len(news)]))
    out.append(lines[-1])
    return out


def rewrite_source(src):
    """Applies the register cache to every lifted function in a generated source file."""
    lines = src.split("\n")
    out, i = [], 0
    while i < len(lines):
        if FUNC_HEAD.match(lines[i]):
            j = i + 1
            while j < len(lines) and lines[j] != "}":
                j += 1
            if j < len(lines):
                out.extend(_rewrite_function(lines[i:j + 1]))
                i = j + 1
                continue
        out.append(lines[i])
        i += 1
    return "\n".join(out)
