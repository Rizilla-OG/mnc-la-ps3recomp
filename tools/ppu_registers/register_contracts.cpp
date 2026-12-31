/*
register_contracts.cpp: looks at all functions of the program together, so that ppu_registers.cpp
copies only those registers between a function's locals and ctx that somebody on the other side of a
call needs.

For every function it finds out what the function reads from ctx, what it may change, and what its
callers want back (contract_t). A function's contract depends on those of the functions it calls and
of those that call it, so all are worked out again until none changes.

First, forwards: what a function changes. The translator has every function keep the registers it has
to give back in locals (_cs_14 to _cs_31) and set them again at its end. Whoever calls it need not
read those from ctx again, nor does the function have to put them there.

Then, backwards: what is needed. A register is needed before a line if the line reads it, or if it
is needed after the line and the line does not set it. What is needed after a call and changed by it
is what the callee is asked for; what is needed at a function's start is what it asks of its callers.

Function pointers, imported functions and the system can be anything. For those the rules hold that
every compiler for the PS3 follows (the 64-bit PowerPC ELF calling conventions): arguments and results
are in certain registers, others keep their value, the rest is lost.

Taken for granted, as the game works that way: every function gives r2 back as it was, and one that is
only ever called, not jumped to, r1 as well.
*/

#include "ppu_registers.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <thread>

// Bits first to last, both included.
static registerSet_t
Range(int first, int last)
{
	registerSet_t set;
	for (int reg = first; reg <= last; reg++)
		set.set(static_cast<size_t>(reg));
	return set;
}

static size_t
Bit(int reg)
{
	return static_cast<size_t>(reg);
}

// Everything that has a place in ctx.
static const registerSet_t inContext = Range(0, NUM_REGISTERS - 1);
// Registers that a function has to give back as they were.
static const registerSet_t givenBack = Range(FIRST_GPR + 14, FIRST_GPR + 31) | Range(FIRST_FPR + 14, FIRST_FPR + 31) |
									   Range(FIRST_VR + 20, FIRST_VR + 31) | Range(FIRST_CR + 2, FIRST_CR + 4);
// r1 and r2: whatever happens in between, they are right in ctx when a function is over. Our own code
// that calls the game's functions counts on it, and nobody has to write them again after a call.
static const registerSet_t alwaysRight = Range(FIRST_GPR + 1, FIRST_GPR + 2);
// Where results are: r3 and r4, f1 to f4, v2.
static const registerSet_t results = Range(FIRST_GPR + 3, FIRST_GPR + 4) | Range(FIRST_FPR + 1, FIRST_FPR + 4) |
									 Range(FIRST_VR + 2, FIRST_VR + 2);

/*
OutsideContract

What holds for any call that leads out of the known program. It reads the stack pointer, r2, the
arguments (r3 to r10, f1 to f13, v2 to v13), r11 and r12 (the number of a system call, the address of
the called function) and ctr.
*/
static contract_t
OutsideContract()
{
	contract_t contract;
	contract.reads = Range(FIRST_GPR + 1, FIRST_GPR + 12) | Range(FIRST_FPR + 1, FIRST_FPR + 13) |
					 Range(FIRST_VR + 2, FIRST_VR + 13) | Range(REG_CTR, REG_CTR);
	contract.changes = inContext & ~givenBack;
	// It may lead back into the program, whose functions leave anything in ctx for the registers they
	// give back.
	contract.clobbers = inContext;
	// The stack pointer, r2, r13 (the thread's own data) and the mode of the vector unit stay. Nothing
	// ever writes the last two.
	for (const int kept : {FIRST_GPR + 1, FIRST_GPR + 2, FIRST_GPR + 13, REG_VSCR})
	{
		contract.changes.reset(Bit(kept));
		contract.clobbers.reset(Bit(kept));
	}
	return contract;
}
static const contract_t outside = OutsideContract();

const contract_t &
OutsideCalls()
{
	return outside;
}

bool
GoesOn(const codeLine_t &line)
{
	return line.kind != LINE_GOTO && line.kind != LINE_EXIT && line.kind != LINE_CALL_EXIT && line.kind != LINE_SWITCH;
}

const contract_t &
ContractOf(const std::vector<function_t> &functions, const codeLine_t &line, contract_t &helper)
{
	if (line.callee >= 0)
		return functions[Bit(line.callee)].contract;
	if (line.callee == CALLEE_OUTSIDE)
		return outside;
	helper.reads = line.reads & inContext;
	helper.changes = helper.clobbers = line.writes & inContext;
	return helper;
}

registerSet_t
WithIdleFields(const registerSet_t &set)
{
	registerSet_t out = set & inContext;
	for (int field = 0; field < NUM_CR; field++)
		if (set[Bit(FIRST_IDLE_CR + field)])
			out.set(Bit(FIRST_CR + field));
	return out;
}

// The set without the registers in `gone`, their other two kinds included.
static registerSet_t
Without(const registerSet_t &set, const registerSet_t &gone)
{
	registerSet_t out = set & ~gone;
	for (int field = 0; field < NUM_CR; field++)
		if (gone[Bit(FIRST_CR + field)])
			out.reset(Bit(FIRST_IDLE_CR + field));
	return out;
}

/*
NeededAtExit

A return: what the callers want. Leaving for another function: what that one reads, and what the
callers want and it does not set. Leaving through a function pointer, which only a jump table does for
a target that it does not list: as for any function pointer.
*/
registerSet_t
NeededAtExit(const std::vector<function_t> &functions, const function_t &function, const codeLine_t &line)
{
	const registerSet_t wanted = function.contract.wanted | alwaysRight;
	if (line.tails.empty() && line.callee == CALLEE_NONE)
		return wanted;
	registerSet_t needed;
	if (line.callee == CALLEE_OUTSIDE)
		needed = outside.reads | (wanted & ~outside.changes);
	for (const int tail : line.tails)
	{
		const contract_t &next = functions[Bit(tail)].contract;
		needed |= next.reads | (wanted & ~next.changes);
	}
	return needed;
}

// What is known at a point of a function, looking forwards from its start.
struct forward_t
{
	bool reached = false;
	registerSet_t kept; // registers that surely have the value they had at the start. For a _cs_n: it has that of gpr n
	bool stackKnown = false; // how far r1 is from where it was at the start is known:
	int64_t stackAt = 0; // bytes
	uint32_t framed = 0; // bit n: the frame has the value of fpr n from the start, at the function's slot for it
};

// Where in the stack frame a function saves a float register, counted from r1 at its start.
struct floatSlots_t
{
	bool known[32] = {};
	int64_t at[32] = {};
};

static bool
Merge(forward_t &into, const forward_t &from)
{
	if (!into.reached)
	{
		into = from;
		return true;
	}
	const forward_t before = into;
	into.kept &= from.kept;
	into.stackKnown = into.stackKnown && from.stackKnown && into.stackAt == from.stackAt;
	into.framed &= from.framed;
	return into.kept != before.kept || into.stackKnown != before.stackKnown || into.framed != before.framed;
}

// Takes `state` over the line. The first save of a float register says where its slot is.
static void
Step(const std::vector<function_t> &functions, const codeLine_t &line, forward_t &state, floatSlots_t &slots)
{
	constexpr size_t stackPointer = FIRST_GPR + 1;
	if (line.kind == LINE_CALL)
	{
		contract_t helper;
		const contract_t &contract = ContractOf(functions, line, helper);
		state.kept &= ~contract.changes;
		if (contract.changes[stackPointer])
			state.stackKnown = false;
		return;
	}
	const bool saved = line.savedCopy >= 0 && state.kept[Bit(FIRST_GPR + line.savedCopy)];
	const bool restored = line.restores >= 0 && state.kept[Bit(FIRST_SAVED + line.restores)];
	const int64_t frameAt = state.stackAt + line.saveOffset;
	if (line.floatSaves >= 0)
	{
		const int reg = line.floatSaves;
		const bool original = state.stackKnown && state.kept[Bit(FIRST_FPR + reg)];
		if (original && !slots.known[reg])
		{
			slots.known[reg] = true;
			slots.at[reg] = frameAt;
		}
		if (original && slots.at[reg] == frameAt)
			state.framed |= 1u << reg;
		else if (!state.stackKnown || (slots.known[reg] && slots.at[reg] == frameAt))
			state.framed &= ~(1u << reg);
	}
	const bool floatRestored = line.floatRestores >= 0 && state.stackKnown && (state.framed >> line.floatRestores & 1) &&
							   slots.at[line.floatRestores] == frameAt;
	state.kept &= ~line.writes;
	if (floatRestored)
		state.kept.set(Bit(FIRST_FPR + line.floatRestores));
	if (saved)
		state.kept.set(Bit(FIRST_SAVED + line.savedCopy));
	if (restored)
		state.kept.set(Bit(FIRST_GPR + line.restores));
	if (line.stackMoves)
		state.stackAt += line.stackStep;
	else if (line.writes[stackPointer])
		state.stackKnown = false;
}

/*
WalkForwards

Finds the state before every line, and where the float registers are saved.
*/
static std::vector<forward_t>
WalkForwards(const std::vector<function_t> &functions, const function_t &function, floatSlots_t &slots)
{
	const std::vector<codeLine_t> &lines = function.lines;
	std::vector<forward_t> before(lines.size());
	before[0].reached = true;
	before[0].kept = inContext;
	before[0].stackKnown = true;
	for (bool again = true; again;)
	{
		again = false;
		for (size_t i = 0; i < lines.size(); i++)
		{
			if (!before[i].reached)
				continue;
			const codeLine_t &line = lines[i];
			forward_t state = before[i];
			Step(functions, line, state, slots);
			for (const int target : line.targets)
				if (Merge(before[Bit(target)], state) && Bit(target) <= i)
					again = true;
			if (GoesOn(line) && i + 1 < lines.size())
				Merge(before[i + 1], state);
		}
	}
	return before;
}

static bool
Leaves(const codeLine_t &line)
{
	return line.kind == LINE_EXIT || line.kind == LINE_EXIT_IF || line.kind == LINE_CALL_EXIT || line.kind == LINE_SWITCH;
}

/*
LostAtExit

Which registers may no longer have the value from the function's start when it leaves in this line,
apart from what a function it leaves for does.
*/
static registerSet_t
LostAtExit(const function_t &function, const codeLine_t &line, forward_t state)
{
	constexpr size_t stackPointer = FIRST_GPR + 1;
	state.kept &= ~line.writes; // a condition that counts ctr down
	registerSet_t lost = inContext & ~state.kept;
	lost[stackPointer] = function.continues && !(state.stackKnown && state.stackAt == 0);
	lost.reset(Bit(FIRST_GPR + 2));
	return lost;
}

/*
FindChanges

A function's changes and clobbers, from those of the functions it calls.
*/
static contract_t
FindChanges(const std::vector<function_t> &functions, const function_t &function)
{
	contract_t contract = function.contract;
	if (function.replaced || !function.converted)
	{
		contract.changes |= outside.changes;
		contract.clobbers |= outside.clobbers;
	}
	if (!function.converted)
	{
		contract.changes = contract.clobbers;
		return contract;
	}
	floatSlots_t slots;
	const std::vector<forward_t> before = WalkForwards(functions, function, slots);
	for (size_t i = 0; i < function.lines.size(); i++)
	{
		const codeLine_t &line = function.lines[i];
		if (!before[i].reached)
			continue;
		if (line.kind == LINE_CALL)
		{
			contract_t helper;
			contract.clobbers |= ContractOf(functions, line, helper).clobbers;
		}
		else
		{
			contract.clobbers |= line.writes & inContext;
		}
		if (!Leaves(line))
			continue;
		contract.changes |= LostAtExit(function, line, before[i]);
		for (const int tail : line.tails)
		{
			contract.changes |= functions[Bit(tail)].contract.changes;
			contract.clobbers |= functions[Bit(tail)].contract.clobbers;
		}
		if (line.callee == CALLEE_OUTSIDE)
		{
			contract.changes |= outside.changes;
			contract.clobbers |= outside.clobbers;
		}
	}
	// Our own code comes between this one and its callers. It gives back what every function has to, but
	// not in ctx.
	if (function.replaced)
		contract.changes &= ~givenBack;
	if (function.open)
		contract.changes |= inContext & ~alwaysRight;
	contract.clobbers |= contract.changes;
	contract.clobbers &= ~alwaysRight;
	return contract;
}

/*
FrameRead

Whether a line reads the 8 bytes at `at` in the stack frame (counted from r1 at the function's start),
apart from those that take float register `except` back from there. The translator addresses the frame
through r1.
*/
static bool
FrameRead(const function_t &function, const std::vector<forward_t> &before, int64_t at, int except)
{
	for (size_t i = 0; i < function.lines.size(); i++)
	{
		const std::string &text = function.lines[i].text;
		if (except >= 0 && function.lines[i].floatRestores == except)
			continue;
		constexpr std::string_view frame = "(ctx->gpr[1], ";
		for (size_t p = text.find(frame); p != std::string::npos; p = text.find(frame, p + 1))
		{
			const size_t name = text.rfind("vm_", p);
			if (name == std::string::npos || (text.compare(name, 7, "vm_read") != 0 && text.compare(name, 13, "vm_plain_read") != 0))
				continue;
			const int64_t place = before[i].stackAt + strtoll(text.c_str() + p + frame.size(), nullptr, 16);
			if (!before[i].stackKnown || (place < at + 8 && place + 8 > at))
				return true;
		}
	}
	return false;
}

/*
KeepFloats

A float register that the function saves in its frame and takes back from there goes into a local
instead (savedFpr14 to savedFpr31). `kept` has the registers that are back to their value wherever the
function leaves.
*/
static void
KeepFloats(function_t &function, const std::vector<forward_t> &before, const floatSlots_t &slots, const registerSet_t &kept)
{
	for (int n = 14; n < 32; n++)
	{
		const size_t reg = Bit(FIRST_FPR + n), copy = Bit(FIRST_SAVED_FPR + n);
		if (!slots.known[n] || !kept[reg] || FrameRead(function, before, slots.at[n], n))
			continue;
		// every line of the kind has to be about the value from the start, and that slot
		bool fits = true;
		for (size_t i = 0; i < function.lines.size(); i++)
		{
			const codeLine_t &line = function.lines[i];
			if (!before[i].reached || (line.floatSaves != n && line.floatRestores != n))
				continue;
			const bool rightPlace = before[i].stackKnown && before[i].stackAt + line.saveOffset == slots.at[n];
			const bool rightValue = line.floatSaves == n ? before[i].kept[reg] : (before[i].framed >> n & 1) != 0;
			fits = fits && rightPlace && rightValue;
		}
		if (!fits)
			continue;
		const std::string name = "savedFpr" + std::to_string(n), place = "ctx->fpr[" + std::to_string(n) + "]";
		for (codeLine_t &line : function.lines)
		{
			const bool saves = line.floatSaves == n;
			if (!saves && line.floatRestores != n)
				continue;
			line.text = saves ? name + " = " + place + ";" : place + " = " + name + ";";
			line.pure = true;
			line.reads.reset();
			line.writes.reset();
			line.reads.set(saves ? reg : copy);
			line.writes.set(saves ? copy : reg);
			line.kills = line.writes;
			function.written.set(copy);
		}
	}
}

/*
DropSaves

A function stores the registers it has to give back in its stack frame, and the translator has it
take them from its _cs_ locals in the end. So nobody reads the stores, if
  - the register is back to its value wherever the function leaves,
  - the frame is gone by then: what the function leaves for cannot be the rest of it, which would
	take the registers from the frame, and
  - no line reads that place in the frame.
*/
static void
DropSaves(const std::vector<function_t> &functions, function_t &function)
{
	floatSlots_t slots;
	const std::vector<forward_t> before = WalkForwards(functions, function, slots);
	registerSet_t kept = inContext;
	for (size_t i = 0; i < function.lines.size(); i++)
	{
		const codeLine_t &line = function.lines[i];
		// A jump table's way out for a target that it does not list is not one the function takes.
		if (!Leaves(line) || !before[i].reached || (line.kind == LINE_SWITCH && line.tails.empty()))
			continue;
		const bool returns = line.tails.empty() && line.callee == CALLEE_NONE;
		const bool frameGone = before[i].stackKnown ? before[i].stackAt == 0 : returns && !function.continues;
		if (!frameGone)
			return;
		kept &= before[i].kept;
	}
	for (size_t i = 0; i < function.lines.size(); i++)
	{
		codeLine_t &line = function.lines[i];
		if (line.saves < FIRST_KEPT || !before[i].reached || !before[i].stackKnown)
			continue;
		const size_t reg = Bit(FIRST_GPR + line.saves);
		// the _cs_ copy holds the value as well, so the end does not take it from the frame
		if (kept[reg] && before[i].kept[reg] && before[i].kept[Bit(FIRST_SAVED + line.saves)])
			line.dropped = !FrameRead(function, before, before[i].stackAt + line.saveOffset, -1);
	}
	KeepFloats(function, before, slots, kept);
}

/*
NeededBefore

Which registers the program needs before a line, wherever they are, from what it needs after it.
*/
static registerSet_t
NeededBefore(const std::vector<function_t> &functions, const function_t &function, const codeLine_t &line)
{
	const registerSet_t &after = line.liveOut;
	switch (line.kind)
	{
		case LINE_CALL:
		{
			contract_t helper;
			const contract_t &contract = ContractOf(functions, line, helper);
			return contract.reads | line.shown | Without(after, contract.changes);
		}
		case LINE_EXIT:
		case LINE_CALL_EXIT:
			return NeededAtExit(functions, function, line);
		case LINE_EXIT_IF:
		case LINE_SWITCH:
			return NeededAtExit(functions, function, line) | line.reads | after;
		default:
			if (line.dropped || (line.pure && (WithIdleFields(after) & line.writes).none() && (after & line.writes).none()))
				return after;
			return line.reads | Without(after, line.kills);
	}
}

/*
WalkBackwards

Fills in every line's liveOut, `before` says what is needed before a line. The sets only grow, so it
can go on from what is there already.
*/
template <typename before_t>
static void
WalkBackwards(std::vector<codeLine_t> &lines, const before_t &before)
{
	for (bool again = true; again;)
	{
		again = false;
		for (size_t i = lines.size(); i-- > 0;)
		{
			codeLine_t &line = lines[i];
			registerSet_t out;
			for (const int target : line.targets)
				out |= before(lines[Bit(target)]);
			if (GoesOn(line) && i + 1 < lines.size())
				out |= before(lines[i + 1]);
			if (out != line.liveOut)
			{
				line.liveOut = out;
				again = true;
			}
		}
	}
}

// What a look at a function says about others: that function `callee` has to leave `wanted` in ctx.
struct request_t
{
	int callee = 0;
	registerSet_t wanted;
};

/*
FindNeeds

What a function reads, and what it wants of those it calls.
*/
static registerSet_t
FindNeeds(const std::vector<function_t> &functions, function_t &function, std::vector<request_t> &requests)
{
	WalkBackwards(function.lines, [&](const codeLine_t &line)
		{ return NeededBefore(functions, function, line); });
	for (const codeLine_t &line : function.lines)
	{
		if (line.kind == LINE_CALL && line.callee >= 0)
		{
			const registerSet_t wanted = WithIdleFields(line.liveOut) & functions[Bit(line.callee)].contract.changes;
			if (wanted.any())
				requests.push_back({line.callee, wanted});
		}
		for (const int tail : line.tails)
		{
			// Also those it gives back but uses the places of: nobody comes between it and the callers to
			// put them right again.
			const contract_t &next = functions[Bit(tail)].contract;
			const registerSet_t wanted = function.contract.wanted & (next.changes | next.clobbers);
			if (wanted.any())
				requests.push_back({tail, wanted});
		}
	}
	const registerSet_t needed = NeededBefore(functions, function, function.lines[0]);
	// A field that is only stored at the start is taken back from there in the end. That is no matter
	// for those callers that never look at it, but for one that wants it here it has to be right.
	const registerSet_t reads = function.continues ? WithIdleFields(needed) : (needed & inContext) | (WithIdleFields(needed) & function.contract.wanted);
	function.contract.idle = WithIdleFields(needed) & ~reads;
	return reads;
}

/*
ForAll

Calls `work` for 0 to count - 1, on several threads.
*/
static void
ForAll(size_t count, unsigned int threads, const std::function<void(size_t)> &work)
{
	std::atomic<size_t> next{0};
	std::vector<std::thread> running;
	for (unsigned int i = 0; i < std::max(threads, 1u); i++)
	{
		running.emplace_back([&]()
			{
			for( size_t at = next++; at < count; at = next++ )
				work( at ); });
	}
	for (std::thread &thread : running)
		thread.join();
}

/*
CheckContracts

A last look at what one function takes for granted about another. Ends the program if it is wrong: the
translated code would be too, and in a way that is hard to find.
*/
static void
CheckContracts(const std::vector<function_t> &functions)
{
	for (const function_t &function : functions)
	{
		const contract_t &mine = function.contract;
		for (const codeLine_t &line : function.lines)
		{
			for (const int tail : line.tails)
			{
				const contract_t &next = functions[Bit(tail)].contract;
				// Callers find what they want in ctx, whoever was the last to run.
				if ((mine.wanted & (next.changes | next.clobbers) & ~next.wanted).any())
				{
					fprintf(stderr, "%s leaves for %s, which does not keep what is wanted\n", function.name.c_str(), functions[Bit(tail)].name.c_str());
					exit(1);
				}
			}
			if (line.kind == LINE_CALL && line.callee >= 0)
			{
				const contract_t &callee = functions[Bit(line.callee)].contract;
				if ((line.liveOut & callee.changes & ~callee.wanted).any())
				{
					fprintf(stderr, "%s wants more than %s leaves\n", function.name.c_str(), functions[Bit(line.callee)].name.c_str());
					exit(1);
				}
			}
		}
	}
}

/*
FindContracts

Works in rounds. In a round, every function that may see something new is looked at, all with the
contracts of the round before; then the new contracts are put in place, and whoever depends on one
that has changed is due in the next round.
*/
void
FindContracts(std::vector<function_t> &functions, bool keepSaves, unsigned int threads)
{
	const size_t count = functions.size();
	std::vector<std::vector<int>> callers(count); // those that call it or leave for it
	for (size_t i = 0; i < count; i++)
		for (const codeLine_t &line : functions[i].lines)
		{
			if (line.callee >= 0)
				callers[Bit(line.callee)].push_back(static_cast<int>(i));
			for (const int tail : line.tails)
				callers[Bit(tail)].push_back(static_cast<int>(i));
		}
	for (std::vector<int> &list : callers)
	{
		std::sort(list.begin(), list.end());
		list.erase(std::unique(list.begin(), list.end()), list.end());
	}

	std::vector<int> due(count), nextDue;
	std::vector<char> isDue(count, 0);
	const auto everybody = [&]()
	{
		due.resize(count);
		for (size_t i = 0; i < count; i++)
			due[i] = static_cast<int>(i);
	};
	const auto addDue = [&](int function)
	{
		if (!isDue[Bit(function)])
		{
			isDue[Bit(function)] = 1;
			nextDue.push_back(function);
		}
	};
	const auto nextRound = [&]()
	{
		due.swap(nextDue);
		nextDue.clear();
		std::fill(isDue.begin(), isDue.end(), 0);
	};

	std::vector<contract_t> found(count);
	for (everybody(); !due.empty(); nextRound())
	{
		ForAll(due.size(), threads, [&](size_t i)
			{ found[i] = FindChanges(functions, functions[Bit(due[i])]); });
		for (size_t i = 0; i < due.size(); i++)
		{
			contract_t &contract = functions[Bit(due[i])].contract;
			if (contract.changes == found[i].changes && contract.clobbers == found[i].clobbers)
				continue;
			contract = found[i];
			for (const int caller : callers[Bit(due[i])])
				addDue(caller);
		}
	}

	// Anybody may be called from outside too, by a function pointer or by our own code, and that one
	// takes results from where they always are.
	for (function_t &function : functions)
		function.contract.wanted = function.contract.changes & (function.converted && !function.open ? results : inContext);
	ForAll(count, threads, [&](size_t i)
		{
		if( functions[i].converted && !keepSaves && !functions[i].open )
			DropSaves( functions, functions[i] ); });

	std::vector<std::vector<request_t>> requests(count);
	for (everybody(); !due.empty(); nextRound())
	{
		// A function's lines are its own, so liveOut can be filled in while others are looked at.
		ForAll(due.size(), threads, [&](size_t i)
			{
			function_t &function = functions[Bit( due[i] )];
			requests[i].clear();
			found[i].reads = function.contract.reads;
			if( function.open || !function.converted )
				found[i].reads |= inContext;
			else if( function.replaced )
				found[i].reads |= outside.reads;
			if( function.converted )
				found[i].reads |= FindNeeds( functions, function, requests[i] ); });
		for (size_t i = 0; i < due.size(); i++)
		{
			contract_t &contract = functions[Bit(due[i])].contract;
			if (contract.reads != found[i].reads)
			{
				contract.reads = found[i].reads;
				for (const int caller : callers[Bit(due[i])])
					addDue(caller);
			}
			for (const request_t &request : requests[i])
			{
				contract_t &asked = functions[Bit(request.callee)].contract;
				if ((request.wanted & ~asked.wanted).none())
					continue;
				asked.wanted |= request.wanted;
				addDue(request.callee);
			}
		}
	}
	CheckContracts(functions);
	// From here on liveOut is about the locals.
	for (function_t &function : functions)
		for (codeLine_t &line : function.lines)
			line.liveOut.reset();
}

/*
StoredBefore

The registers whose local may be newer than ctx and that somebody reads there. For a jump table it is
what the way out for a target that it does not list needs, and what the function has changed of the
registers it has to give back.
*/
registerSet_t
StoredBefore(const std::vector<function_t> &functions, const function_t &function, const codeLine_t &line)
{
	if (line.kind == LINE_CALL)
	{
		contract_t helper;
		return line.dirtyIn & (ContractOf(functions, line, helper).reads | line.shown);
	}
	registerSet_t needed = NeededAtExit(functions, function, line);
	if (line.kind == LINE_SWITCH)
		needed |= givenBack & function.written;
	return (line.dirtyIn | (line.writes & inContext)) & needed;
}

/*
FindDirty

For every line, which registers may be newer in their local than in ctx. Goes over the lines until
nothing changes; the sets only grow.
*/
void
FindDirty(const std::vector<function_t> &functions, function_t &function)
{
	std::vector<codeLine_t> &lines = function.lines;
	for (bool again = true; again;)
	{
		again = false;
		for (size_t i = 0; i < lines.size(); i++)
		{
			const codeLine_t &line = lines[i];
			registerSet_t out = line.dirtyIn | (line.writes & inContext);
			if (line.kind == LINE_CALL)
			{
				// What it reads was brought up to date, what it changes is right in ctx if anybody needs it,
				// and what it has written there although the register is as before is of no use.
				contract_t helper;
				const contract_t &contract = ContractOf(functions, line, helper);
				out = (line.dirtyIn & ~contract.reads & ~contract.changes) | (contract.clobbers & ~contract.changes);
			}
			const auto merge = [&](size_t next)
			{
				const registerSet_t sum = lines[next].dirtyIn | out;
				if (sum != lines[next].dirtyIn)
				{
					lines[next].dirtyIn = sum;
					again = again || next <= i; // further down is still to come in this round
				}
			};
			for (const int target : line.targets)
				merge(Bit(target));
			if (GoesOn(line) && i + 1 < lines.size())
				merge(i + 1);
		}
	}
}

/*
StoredAfter

An import is the last thing that its stub calls. What the callers want and the import may have used the
places of, though it gives it back, has to be written after it.
*/
registerSet_t
StoredAfter(const function_t &function, const codeLine_t &line)
{
	if (line.kind != LINE_CALL_EXIT)
		return {};
	return function.contract.wanted & outside.clobbers & ~outside.changes;
}

/*
LiveBefore

Writing a register back to ctx reads its local. What a call changes is read from ctx again after it,
all else stays in the local.
*/
registerSet_t
LiveBefore(const std::vector<function_t> &functions, const function_t &function, const codeLine_t &line)
{
	const registerSet_t &after = line.liveOut;
	switch (line.kind)
	{
		case LINE_CALL:
		{
			contract_t helper;
			return StoredBefore(functions, function, line) | Without(after, ContractOf(functions, line, helper).changes);
		}
		case LINE_EXIT:
		case LINE_CALL_EXIT:
			return StoredBefore(functions, function, line) | StoredAfter(function, line);
		case LINE_EXIT_IF:
		case LINE_SWITCH:
			return StoredBefore(functions, function, line) | line.reads | after;
		default:
			return NeededBefore(functions, function, line);
	}
}

void
FindLive(const std::vector<function_t> &functions, function_t &function)
{
	WalkBackwards(function.lines, [&](const codeLine_t &line)
		{ return LiveBefore(functions, function, line); });
}
