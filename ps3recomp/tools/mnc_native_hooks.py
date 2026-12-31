"""mnc: entry and exit hooks in lifted SPU functions, for native replacements.

A hot function of an SPU job can be replaced by host code without anybody editing the
lifted source: the lifter is told the function's address and the name of a host function,
and the lifted function then asks that host function first.

  --native-entry ADDR=SYMBOL[,ADDR=SYMBOL...]
      The lifted function at ADDR starts with a call of  int SYMBOL(spu_context*).
      Nonzero: SYMBOL has done the function's whole work (its results are in the context
      and the local store, as the SPU ABI wants them), and the lifted function returns to
      its caller at once. Zero: the lifted body runs as usual.

      ADDR-NEXT=SYMBOL is for a function the lifter has cut into chunks: nonzero means that the
      work up to NEXT is done, and the lifted code goes on with the chunk at NEXT.

  --native-exit START-END=SYMBOL[,START-END=SYMBOL...]
      void SYMBOL(const spu_context*) is called just before every function return (bi $0) in the
      chunks whose address lies in START..END, with the registers already written back to
      the context. This is for comparing a native replacement with the lifted code.

  --native-loop ADDR[-EXIT]=SYMBOL:IN+IN+...[>OUT+OUT+...][,...]
      A loop in the middle of a function. At the label ADDR (its first instruction, inside a
      merged group) the registers IN are put into the context and  int SYMBOL(spu_context*)  is
      called. Nonzero: SYMBOL has done rounds of the loop. The registers OUT are taken from the
      context, and the lifted code goes on at EXIT, or without one at ADDR itself: then SYMBOL
      leaves the last round to the lifted loop, which ends it in its own way. SYMBOL is asked
      again whenever ADDR is reached, so it has to know a loop that is under way. Zero: nothing
      was done. Needs --gpr-locals.

All symbols are weak references, so a build that does not define them links and runs as
before. The pass works on the finished source text, after --gpr-locals, like mnc_gpr_locals.
"""

_FUNC_TAIL = "(spu_context* ctx) {"
_FUNC_MARK = "spu_func_"
_RETURN = "SPU_RET(ctx);"


def _function_address(line):
    """The local-store address of the lifted function a line opens, or None."""
    if not (line.startswith("void ") and line.endswith(_FUNC_TAIL) and _FUNC_MARK in line):
        return None
    digits = line.split(_FUNC_MARK)[-1][:8]
    try:
        return int(digits, 16)
    except ValueError:
        return None


def _parse_entries(spec):
    """'0x83E0=name,0x2BF8-0x31B0=other' -> {0x83E0: (None, 'name'), 0x2BF8: (0x31B0, 'other')}"""
    entries = {}
    for item in [s.strip() for s in spec.split(",") if s.strip()]:
        span, symbol = item.split("=")
        address, _, following = span.partition("-")
        entries[int(address, 0)] = (int(following, 0) if following else None, symbol.strip())
    return entries


def _parse_exits(spec):
    """'0x83E0-0x92F4=name,...' -> [(0x83E0, 0x92F4, 'name')]"""
    exits = []
    for item in [s.strip() for s in spec.split(",") if s.strip()]:
        span, symbol = item.split("=")
        first, last = span.split("-")
        exits.append((int(first, 0), int(last, 0), symbol.strip()))
    return exits


def _parse_loops(spec):
    """'0x365B8-0x36780=name:30+81>30,...' -> {0x365B8: (0x36780 or None, 'name', [30, 81], [30])}"""
    loops = {}
    for item in [s.strip() for s in spec.split(",") if s.strip()]:
        span, rest = item.split("=")
        symbol, registers = rest.split(":")
        first, _, last = span.partition("-")
        taken, _, given = registers.partition(">")
        numbers = [[int(r) for r in part.split("+") if r.strip()] for part in (taken, given)]
        loops[int(first, 0)] = (int(last, 0) if last else None, symbol.strip(), numbers[0], numbers[1])
    return loops


def _loop_hook(address, exit_address, symbol, taken, given):
    """The lines after the label of a loop with a native version."""
    put = " ".join(f"SPU_REG_PUT(ctx->gpr[{r}], gpr{r});" for r in taken)
    get = " ".join(f"gpr{r} = SPU_REG_GET(ctx->gpr[{r}]);" for r in given)
    leave = f" goto loc_{exit_address:08X};" if exit_address is not None else ""
    return [f"    /* mnc: --native-loop: {symbol} may do rounds of the loop at 0x{address:X} */",
            f"    {{ extern int {symbol}(spu_context*) __attribute__((weak)); "
            f"if ({symbol}) {{ {put} if ({symbol}(ctx)) {{ {get}{leave} }} }} }}"]


def rewrite_source(source, entry_spec, exit_spec, loop_spec=""):
    """Returns the source with the hooks in. Raises ValueError when a hook found no place,
    so a wrong address cannot pass silently."""
    entries = _parse_entries(entry_spec or "")
    exits = _parse_exits(exit_spec or "")
    loops = _parse_loops(loop_spec or "")
    loop_labels = {f"loc_{address:08X}:": address for address in loops}
    placed_entries = set()
    placed_exits = set()
    placed_loops = set()
    out = []
    current = None    # address of the function the line is in
    for line in source.split("\n"):
        address = _function_address(line)
        if address is not None:
            current = address
            out.append(line)
            following, symbol = entries.get(address, (None, None))
            leave = _RETURN
            what = "do this function's whole work"
            if following is not None:
                name = line[len("void "):-len(_FUNC_TAIL)]
                target = f"{name[:-8]}{following:08X}"
                if f"void {target}{_FUNC_TAIL}" not in source:
                    raise ValueError(f"native hook at {address:#x}: no function at {following:#x}")
                leave = f"SPU_DIRECT(ctx, 0x{following:X}, {target});"
                what = f"do the work up to 0x{following:X}"
            if symbol:
                out.append("    /* mnc: --native-entry: " + symbol + " may " + what + " */")
                out.append("    { extern int " + symbol + "(spu_context*) __attribute__((weak)); "
                           "if (" + symbol + " && " + symbol + "(ctx)) { " + leave + " } }")
                placed_entries.add(address)
            continue
        if line.strip() in loop_labels:
            start = loop_labels[line.strip()]
            out.append(line)
            out += _loop_hook(start, *loops[start])
            placed_loops.add(start)
            continue
        if current is not None and _RETURN in line:
            for first, last, symbol in exits:
                if first <= current <= last:
                    hook = ("{ extern void " + symbol + "(const spu_context*) __attribute__((weak)); "
                            "if (" + symbol + ") " + symbol + "(ctx); " + _RETURN + " }")
                    line = line.replace(_RETURN, "/* mnc: --native-exit */ " + hook)
                    placed_exits.add((first, last, symbol))
                    break
        out.append(line)
    missing = [hex(a) for a in entries if a not in placed_entries]
    missing += [hex(first) + "-" + hex(last) for first, last, symbol in exits
                if (first, last, symbol) not in placed_exits]
    missing += [hex(a) for a in loops if a not in placed_loops]
    if missing:
        raise ValueError("native hook found no place: " + ", ".join(missing))
    return "\n".join(out)
