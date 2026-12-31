/*
ppu_registers.cpp: moves the registers of translated PPU functions out of memory.

ps3recomp's translator turns every PS3 instruction into one line of C++ that works on
`ctx`, the thread's registers in memory. The compiler has to take each of those lines
literally: any store to guest memory could have changed ctx, so nearly every value is
written out and read back between two instructions.

This tool reads the translator's output and writes the same functions with the registers
in local variables, which the compiler keeps in CPU registers. ctx is brought up to date
only where somebody else looks at it, and only as far as that one does: before a call with
what the called function reads, before the function ends with what its callers want from it.
After a call, what is still needed and was changed by it is read from ctx again. Who reads,
changes and wants what is worked out over the whole program in register_contracts.cpp.

It also replaces the long spelled out vector instructions (a loop over 16 bytes for a
shuffle) with calls of the functions in ppu_vector_ops.h, and reads and writes guest memory
with the short forms in ppu_memory_ops.h.

What it relies on: the translator writes one instruction per line, labels on lines of
their own, and names registers only as ctx->gpr[n], ctx->fpr[n], ctx->vr[n], ctx->cr,
ctx->xer and ctx->ctr. A function with a line that does not fit is left as it was, and
counted.

A folder given with --replaced has the build files (.cmake) that put our own code in place of game
functions, with the linker's --wrap=_Z13func_XXXXXXXX. Our code may use ctx as any function would.

--shown <return address>:<n> is for our own code behind an imported function that looks at gpr n of the
game function calling it there. By the rules it could not, so that has to be said.

--open <first>:<last> is to find a function that goes wrong: those with an address in that range get and
give everything through ctx.

--keep-saves leaves the stores of saved registers in the stack frame, which nobody reads. It is for
compare_functions.sh, whose random addresses may well lead there.

Besides the code it writes ppu_contracts.txt, a line for each function with its address and what it
reads, changes, clobbers and is wanted to leave in ctx, for compare_functions.sh.

usage: ppu_registers <translated folder> <output folder> [--replaced <folder>] [--shown <address>:<n>]... [--keep-saves] [threads]
*/

#include "ppu_registers.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

namespace fs = std::filesystem;

// The whole condition register, for FindRegister: the sets have its fields one by one.
constexpr int REG_CR_WORD = NUM_BITS;

// Counts for the summary, over all files.
struct totals_t
{
	std::atomic<int> functions{0};
	std::atomic<int> leftAlone{0};
	std::atomic<int> vectorOps{0};
	std::atomic<int> plainAccesses{0};
	std::atomic<int> droppedSaves{0};
	std::atomic<int> copies{0};
	std::atomic<bool> failed{false};
};

// Return address of a call, as in the code ("0x005632AC"), and the registers it shows: from --shown.
static std::unordered_map<std::string, registerSet_t> shownRegisters;

static totals_t totals;
static std::mutex printLock;

/*
Fail

Says what went wrong in which function. The function stays as the translator wrote it.
*/
static void
Fail(const std::string &functionName, const char *why, const std::string &line)
{
	const std::lock_guard<std::mutex> hold(printLock);
	fprintf(stderr, "%s left alone, %s: %.160s\n", functionName.c_str(), why, line.c_str());
}

/*
LocalName

The local variable that takes a register's place.
*/
static std::string
LocalName(int reg)
{
	if (reg == REG_CR_WORD)
		return "crWord";
	if (reg == REG_XER)
		return "xerWord";
	if (reg == REG_CTR)
		return "ctrWord";
	if (reg == REG_VSCR)
		return "vscrWord";
	if (reg >= FIRST_VR)
		return "vr" + std::to_string(reg - FIRST_VR);
	if (reg >= FIRST_FPR)
		return "fpr" + std::to_string(reg - FIRST_FPR);
	return "gpr" + std::to_string(reg);
}

/*
ContextName

The same register as the rest of the program sees it.
*/
static std::string
ContextName(int reg)
{
	if (reg == REG_CR_WORD)
		return "ctx->cr";
	if (reg == REG_XER)
		return "ctx->xer";
	if (reg == REG_CTR)
		return "ctx->ctr";
	if (reg == REG_VSCR)
		return "ctx->vscr";
	if (reg >= FIRST_VR)
		return "ctx->vr[" + std::to_string(reg - FIRST_VR) + "]";
	if (reg >= FIRST_FPR)
		return "ctx->fpr[" + std::to_string(reg - FIRST_FPR) + "]";
	return "ctx->gpr[" + std::to_string(reg) + "]";
}

/*
LocalType

The local variable's type, the one the register has in ppu_context.
*/
static const char *
LocalType(int reg)
{
	if (reg == REG_CR_WORD || reg == REG_XER || reg == REG_VSCR)
		return "uint32_t";
	if (reg >= FIRST_VR && reg < FIRST_CR)
		return "ppu_vr";
	if (reg >= FIRST_FPR && reg < FIRST_VR)
		return "double";
	return "uint64_t";
}

static bool
IsNameChar(char c)
{
	return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

static bool
EndsWith(std::string_view text, std::string_view end)
{
	return text.size() >= end.size() && text.substr(text.size() - end.size()) == end;
}

static bool
StartsWith(std::string_view text, std::string_view start)
{
	return text.substr(0, start.size()) == start;
}

/*
FindRegister

The next register named in `text` at or after `from`: "ctx->" and what follows. Returns where it
starts and sets `end` to the character after it and `reg` to the register, -1 for a part of ctx
that stays in memory (lr, fpscr, the reservation). Returns npos when there is none.
Vscr is special: the flag that an instruction leaves in it goes to memory, by its address, and
the local is only for reading the mode in it, which no instruction of the game changes.
A `ctx` that is handed over as a whole is not found here, see PassesContext.
*/
static size_t
FindRegister(std::string_view text, size_t from, size_t &end, int &reg)
{
	const size_t at = text.find("ctx->", from);
	if (at == std::string_view::npos)
		return at;
	size_t p = at + 5;
	const size_t nameAt = p;
	while (p < text.size() && IsNameChar(text[p]))
		p++;
	const std::string_view name = text.substr(nameAt, p - nameAt);
	reg = -1;
	end = p;
	if (name == "cr")
		reg = REG_CR_WORD;
	else if (name == "xer")
		reg = REG_XER;
	else if (name == "ctr")
		reg = REG_CTR;
	else if (name == "vscr" && !EndsWith(text.substr(0, at), "&"))
		reg = REG_VSCR;
	else if (name == "gpr" || name == "fpr" || name == "vr")
	{
		const int first = name == "gpr" ? FIRST_GPR : name == "fpr" ? FIRST_FPR
																	: FIRST_VR;
		reg = first + atoi(std::string(text.substr(p + 1, 2)).c_str());
		end = text.find(']', p) + 1;
	}
	return at;
}

/*
PassesContext

Whether the line hands ctx to somebody: a call of another function, or of the system.
*/
static bool
PassesContext(std::string_view text)
{
	for (size_t at = text.find("ctx"); at != std::string_view::npos; at = text.find("ctx", at + 3))
	{
		if (at > 0 && IsNameChar(text[at - 1]))
			continue;
		if (at + 3 < text.size() && IsNameChar(text[at + 3]))
			continue;
		if (text.substr(at + 3, 2) != "->")
			return true;
	}
	return false;
}

/*
FirstArgumentOf

`before` is the text up to the "&" of an address. If that address is the first argument of a call,
returns the called function's name, else nothing.
*/
static std::string_view
FirstArgumentOf(std::string_view before)
{
	if (before.empty() || before.back() != '(')
		return {};
	before.remove_suffix(1);
	size_t start = before.size();
	while (start > 0 && IsNameChar(before[start - 1]))
		start--;
	return before.substr(start);
}

/*
StripCast

`before` without a pointer cast at its end: "x = (uint8_t*)" becomes "x = ".
*/
static std::string_view
StripCast(std::string_view before)
{
	if (!EndsWith(before, "*)"))
		return before;
	const size_t open = before.rfind('(');
	return open == std::string_view::npos ? before : before.substr(0, open);
}

/*
FoldOverflow

Every comparison copies the summary overflow bit of xer into the condition register. No instruction of
the game ever sets it (they set the carry only, any other use ends the program), so it is left out.
*/
static void
FoldOverflow(std::string &text)
{
	static constexpr std::string_view forms[] = {
		" | ((ctx->xer >> 31) & 1u)", " | ((ctx->xer >> 31) << 28)", " _c |= (uint32_t)((ctx->xer >> 31) & 1u);"};
	for (const std::string_view form : forms)
		for (size_t at = text.find(form); at != std::string::npos; at = text.find(form, at))
			text.erase(at, form.size());
	constexpr std::string_view assignment = "ctx->xer = ", carryOnly = "ctx->xer = (ctx->xer & ~(1u << 29)) | ";
	bool known = text.find("ctx->xer >> 31") == std::string::npos;
	for (size_t at = text.find(assignment); at != std::string::npos; at = text.find(assignment, at + 1))
		known = known && text.compare(at, carryOnly.size(), carryOnly) == 0;
	if (!known)
	{
		fprintf(stderr, "a use of xer that this tool does not know: %s\n", text.c_str());
		exit(1);
	}
}

/*
NoteFields

Which fields of the condition register the line reads and sets. Returns false when it uses it in a way
not known here.
*/
static bool
NoteFields(codeLine_t &line)
{
	const std::string &text = line.text;
	constexpr std::string_view name = "ctx->cr";
	for (size_t at = text.find(name); at != std::string::npos; at = text.find(name, at + 1))
	{
		const char *after = text.c_str() + at + name.size();
		if (IsNameChar(*after))
			continue;
		unsigned int number = 0;
		int length = 0;
		// " = (ctx->cr & mask) | ...": the fields in the mask stay
		constexpr std::string_view keepsSome = " = (ctx->cr & ";
		if (StartsWith(after, keepsSome))
		{
			after += keepsSome.size();
			uint32_t mask = 0;
			if (sscanf(after, "~(0xFu << %u))%n", &number, &length) == 1 && length)
				mask = ~(0xFu << number);
			else if (sscanf(after, "~(1u << (31 - %u)))%n", &number, &length) == 1 && length)
				mask = ~(1u << (31 - number));
			else if (sscanf(after, "~0x%Xu)%n", &number, &length) == 1 && length)
				mask = ~number;
			else if (sscanf(after, "0x%Xu)%n", &number, &length) == 1 && length)
				mask = number;
			else
				return false;
			for (int field = 0; field < NUM_CR; field++)
			{
				const uint32_t stays = mask >> (28 - 4 * field) & 0xF;
				const size_t reg = static_cast<size_t>(FIRST_CR + field);
				if (stays == 0xF)
					continue;
				line.writes.set(reg);
				if (stays)
					line.reads.set(reg); // single bits change
				else
					line.kills.set(reg);
			}
			at = static_cast<size_t>(after - text.c_str());
			continue;
		}
		// one bit or one field of it
		if (sscanf(after, " >> (31 - %u))%n", &number, &length) == 1 && length && number < 32)
			line.reads.set(static_cast<size_t>(FIRST_CR) + number / 4);
		else if (sscanf(after, " >> %u)%n", &number, &length) == 1 && length && number < 32)
			line.reads.set(static_cast<size_t>(FIRST_CR) + 7 - number / 4);
		// "= ctx->cr & mask;"
		else if (sscanf(after, " & 0x%Xu;%n", &number, &length) == 1 && length)
		{
			for (int field = 0; field < NUM_CR; field++)
				if (number >> (28 - 4 * field) & 0xF)
					line.reads.set(static_cast<size_t>(FIRST_CR + field));
		}
		// "= ctx->cr;"
		else if (*after == ';' && EndsWith(std::string_view(text).substr(0, at), " = "))
		{
			for (int field = 0; field < NUM_CR; field++)
				line.reads.set(static_cast<size_t>(FIRST_IDLE_CR + field));
		}
		else
			return false;
	}
	return true;
}

/*
NoteSaved

What the line does with the translator's _cs_ locals, the stack pointer and the stack frame: the
forms that register_contracts.cpp follows.
*/
static void
NoteSaved(codeLine_t &line)
{
	const std::string &text = line.text;
	constexpr std::string_view name = "_cs_";
	for (size_t at = text.find(name); at != std::string::npos; at = text.find(name, at + 1))
	{
		const size_t reg = static_cast<size_t>(FIRST_SAVED + atoi(text.c_str() + at + name.size()));
		if (at == 9 && StartsWith(text, "uint64_t "))
		{
			line.writes.set(reg);
			line.kills.set(reg);
		}
		else
			line.reads.set(reg);
	}
	int a = 0, b = 0, length = 0;
	long long distance = 0;
	const auto whole = [&]()
	{ return length == static_cast<int>(text.size()); };
	if (sscanf(text.c_str(), "uint64_t _cs_%d = ctx->gpr[%d];%n", &a, &b, &length) == 2 && whole() && a == b)
		line.savedCopy = a;
	length = 0;
	if (sscanf(text.c_str(), "ctx->gpr[%d] = _cs_%d;%n", &a, &b, &length) == 2 && whole() && a == b)
		line.restores = a;
	length = 0;
	if (sscanf(text.c_str(), "vm_plain_write64(ctx->gpr[1], %lli, ctx->gpr[%d]);%n", &distance, &a, &length) == 2 && whole())
	{
		line.saves = a;
		line.saveOffset = distance;
	}
	// Only a register that a function has to give back is ever stored just to be saved. An argument may
	// be stored as a variable that somebody else gets the address of and changes: what is loaded from there
	// later is another value (EBOOT 0x00038D00 multiplies its argument by a power of ten that way).
	length = 0;
	if (sscanf(text.c_str(), "{ uint64_t tmp; memcpy(&tmp, &ctx->fpr[%d], 8); vm_plain_write64(ctx->gpr[1], %lli, tmp); }%n", &a, &distance, &length) == 2 && whole() && a >= FIRST_KEPT)
	{
		line.floatSaves = a;
		line.saveOffset = distance;
	}
	length = 0;
	if (sscanf(text.c_str(), "{ uint64_t tmp = vm_plain_read64(ctx->gpr[1], %lli); memcpy(&ctx->fpr[%d], &tmp, 8); }%n", &distance, &a, &length) == 2 && whole() && a >= FIRST_KEPT)
	{
		line.floatRestores = a;
		line.saveOffset = distance;
	}
	length = 0;
	long long distanceAgain = 0;
	if ((sscanf(text.c_str(), "vm_plain_write64(ctx->gpr[1], %lli, ctx->gpr[1]); ctx->gpr[1] += %lli;%n", &distance, &distanceAgain, &length) == 2 &&
			whole() && distance == distanceAgain) ||
		(length = 0, sscanf(text.c_str(), "ctx->gpr[1] = ctx->gpr[1] + (int64_t)(%lli);%n", &distance, &length) == 1 && whole()))
	{
		line.stackMoves = true;
		line.stackStep = distance;
	}
}

/*
IsPure

Whether all the line does is to set registers. It may then be left out if nobody needs those, and so
may what only it reads. Everything it calls has to be known to do no more than that.
*/
static bool
IsPure(const std::string &text)
{
	// what stays in ctx, and the ways to write memory without a call
	for (const char *use : {"ctx->lr =", "fpscr", "guestMemory", "volatile", "asm"})
		if (text.find(use) != std::string::npos)
			return false;
	for (size_t open = text.find('('); open != std::string::npos; open = text.find('(', open + 1))
	{
		size_t start = open;
		while (start > 0 && IsNameChar(text[start - 1]))
			start--;
		const std::string_view name = std::string_view(text).substr(start, open - start);
		if (name.empty())
			continue; // a cast or an expression
		bool known = false;
		for (const char *family : {"ppc_", "vmx_v", "ppu_f"})
			known = known || StartsWith(name, family);
		for (const char *function : {"if", "for", "sizeof", "memcpy", "memset", "fabs", "sqrt", "ppu_vstu4", "VM_RAW_LD", "N",
				 "__builtin_clz", "__builtin_clzll"}) // N: from a remark of the translator
			known = known || name == function;
		if (!known)
			return false;
	}
	return true;
}

/*
NoteClears

Two instructions name a vector register as a source although its old value plays no part: "exclusive or"
of a register with itself, which is how the game's compiler makes zero, and the load of a single lane,
which the translator starts with clearing the whole register. Taken for a read, the register would be
fetched from ctx, and whoever changed it before would leave it there, for nobody.
*/
static void
NoteClears(codeLine_t &line)
{
	int target = 0, a = 0, b = 0, length = 0;
	if (sscanf(line.text.c_str(), "Vec_Xor(&ctx->vr[%d], &ctx->vr[%d], &ctx->vr[%d]);%n", &target, &a, &b, &length) == 3 &&
		length == static_cast<int>(line.text.size()) && a == b)
	{
		line.reads.reset(static_cast<size_t>(FIRST_VR + a));
		return;
	}
	constexpr std::string_view cleared = " ea &= ~3ULL; memset(&ctx->vr[";
	const size_t at = line.text.find(cleared);
	if (at == std::string::npos || !StartsWith(line.text, "{ uint64_t ea = "))
		return;
	const size_t reg = static_cast<size_t>(FIRST_VR + atoi(line.text.c_str() + at + cleared.size()));
	line.reads.reset(reg);
	line.kills.set(reg);
}

/*
NoteRegisters

Fills in which registers the line reads, may change, and sets as a whole. Whatever is not
recognized counts as both read and changed, which is always safe: the register is then written to
ctx once more than needed.
*/
static void
NoteRegisters(codeLine_t &line)
{
	const std::string_view text = line.text;
	// After one of these, a statement may not be carried out, or only in part.
	const size_t conditionalAt = std::min({text.find("if ("), text.find("for ("), text.find("for("),
		text.find("while"), text.find("switch"), text.size()});
	size_t end = 0;
	int reg = 0;
	for (size_t at = FindRegister(text, 0, end, reg); at != std::string_view::npos; at = FindRegister(text, end, end, reg))
	{
		if (reg < 0 || reg == REG_CR_WORD) // see NoteFields
			continue;
		const std::string_view before = text.substr(0, at);
		std::string_view after = text.substr(end);
		const bool always = at < conditionalAt;

		// All that is ever in xer is the carry, so setting that sets all of it.
		if (reg == REG_XER && StartsWith(after, " & ~(1u << 29))"))
			continue;
		if (reg == REG_XER && (EndsWith(before, "ppc_sraw(&") || EndsWith(before, "ppc_srad(&")))
		{
			line.writes.set(REG_XER);
			line.kills.set(REG_XER);
			continue;
		}

		if (EndsWith(before, "&") && !EndsWith(before, "&&"))
		{
			const std::string_view place = before.substr(0, before.size() - 1);
			const std::string_view bare = StripCast(place);
			const std::string_view callee = FirstArgumentOf(place);
			const bool source = EndsWith(place, ", ") || EndsWith(bare, "* a = ") || EndsWith(bare, "* b = ") ||
								EndsWith(bare, "* c = ") || EndsWith(bare, "* a=") || EndsWith(bare, "* b=") ||
								EndsWith(bare, "* c=") || EndsWith(bare, "val = (");
			if (source)
			{
				line.reads.set(reg);
				continue;
			}
			if (StartsWith(callee, "vmx_v") || StartsWith(callee, "Vec_") || callee == "vm_raw_ld16" ||
				callee == "ppu_vstu4" || callee == "memset" || callee == "memcpy")
			{
				// a whole register: the vector functions write 16 bytes, memcpy the 8 of an fpr or all 16
				line.writes.set(reg);
				if (always)
					line.kills.set(reg);
				continue;
			}
			line.reads.set(reg);
			line.writes.set(reg);
			continue;
		}

		while (!after.empty() && after.front() == ' ')
			after.remove_prefix(1);
		const bool stepped = EndsWith(before, "--") || EndsWith(before, "++") || StartsWith(after, "++") || StartsWith(after, "--");
		const bool changed = after.size() > 1 && after[1] == '=' && strchr("+-*/|&^%", after[0]) != nullptr;
		if (stepped || changed || StartsWith(after, "<<=") || StartsWith(after, ">>="))
		{
			line.reads.set(reg);
			line.writes.set(reg);
		}
		else if (after.size() > 1 && after[0] == '=' && after[1] != '=')
		{
			line.writes.set(reg);
			if (always)
				line.kills.set(reg);
		}
		else
		{
			line.reads.set(reg);
		}
	}
	NoteClears(line);
	// A register the line reads as well is needed before it, set as a whole or not.
	line.kills &= ~line.reads;
}

/*
AfterCondition

Where the statement of "if (...) statement" starts, 0 when the text is not of that form.
*/
static size_t
AfterCondition(std::string_view text)
{
	if (!StartsWith(text, "if ("))
		return 0;
	int depth = 0;
	for (size_t i = 3; i < text.size(); i++)
	{
		if (text[i] == '(')
			depth++;
		else if (text[i] == ')' && --depth == 0)
		{
			i++;
			while (i < text.size() && text[i] == ' ')
				i++;
			return i;
		}
	}
	return 0;
}

/*
Classify

Finds out what kind of line this is, and which function it calls or goes on in. `labels` has the line
number of every label, `functionIndex` the place of every function. Returns why the function cannot be
converted, or nullptr.
*/
static const char *
Classify(codeLine_t &line, const std::unordered_map<std::string, int> &labels, const std::unordered_map<std::string, int> &functionIndex)
{
	const std::string &text = line.text;
	if (line.kind == LINE_LABEL)
		return nullptr;

	for (size_t at = text.find("goto "); at != std::string::npos; at = text.find("goto ", at + 5))
	{
		const size_t end = text.find(';', at);
		const auto found = labels.find(text.substr(at + 5, end - at - 5));
		if (found == labels.end())
			return "jump to nowhere";
		line.targets.push_back(found->second);
	}
	constexpr std::string_view goesOnIn = "{ g_trampoline_fn = (void(*)(void*))";
	constexpr size_t nameSize = 13; // func_XXXXXXXX
	for (size_t at = text.find(goesOnIn); at != std::string::npos; at = text.find(goesOnIn, at + 1))
	{
		const auto found = functionIndex.find(text.substr(at + goesOnIn.size(), nameSize));
		if (found == functionIndex.end())
			return "goes on in an unknown function";
		line.tails.push_back(found->second);
	}
	const bool jumps = !line.targets.empty();
	const bool leaves = text.find("return") != std::string::npos;

	if (StartsWith(text, "switch ("))
	{
		if (!StartsWith(text, "switch ((uint32_t)ctx->ctr) { ") || !EndsWith(text, " default: ps3_indirect_call(ctx); return; } return;"))
			return "unknown jump table";
		line.kind = LINE_SWITCH;
		line.callee = CALLEE_OUTSIDE;
		line.reads.set(REG_CTR);
		return nullptr;
	}
	if (PassesContext(text))
	{
		if (jumps)
			return "a call and a jump in one line";
		if (!line.tails.empty() || text.find("if (") != std::string::npos)
			return "unknown call";
		line.kind = leaves ? LINE_CALL_EXIT : LINE_CALL;
		if (text.find("ps3_indirect_call(ctx)") != std::string::npos || text.find("ps3_hle_call(") != std::string::npos ||
			text.find("lv2_syscall(ctx)") != std::string::npos)
		{
			line.callee = CALLEE_OUTSIDE;
			return nullptr;
		}
		if (text.find("ppu_mtfsf(ctx,") != std::string::npos)
		{
			line.callee = CALLEE_HELPER;
			NoteRegisters(line);
			return nullptr;
		}
		// "ctx->lr = 0x...; func_XXXXXXXX(ctx); DRAIN_TRAMPOLINE(ctx);"
		constexpr std::string_view after = "(ctx); DRAIN_TRAMPOLINE(ctx);";
		const size_t end = text.size() - std::min(text.size(), after.size());
		const auto found = end >= nameSize ? functionIndex.find(text.substr(end - nameSize, nameSize)) : functionIndex.end();
		if (!EndsWith(text, after) || found == functionIndex.end())
			return "call of an unknown function";
		line.callee = found->second;
		return nullptr;
	}
	const size_t statement = AfterCondition(text);
	const std::string_view rest = std::string_view(text).substr(statement);
	if (jumps)
	{
		if (line.targets.size() != 1 || !StartsWith(rest, "goto "))
			return "unknown jump";
		line.kind = statement ? LINE_BRANCH : LINE_GOTO;
		return nullptr;
	}
	if (leaves)
	{
		if (rest != "return;" && line.tails.size() != 1)
			return "unknown exit";
		line.kind = statement ? LINE_EXIT_IF : LINE_EXIT;
		line.exitAt = statement;
		return nullptr;
	}
	if (text.find("g_trampoline_fn") != std::string::npos)
		return "unknown use of the trampoline";
	line.pure = IsPure(text);
	return nullptr;
}

/*
WithLocals

The text with every register that moved replaced by its local.
*/
static std::string
WithLocals(std::string_view text)
{
	std::string out;
	out.reserve(text.size());
	size_t done = 0, end = 0;
	int reg = 0;
	for (size_t at = FindRegister(text, 0, end, reg); at != std::string_view::npos; at = FindRegister(text, end, end, reg))
	{
		out.append(text.substr(done, at - done));
		if (reg < 0)
			out.append(text.substr(at, end - at));
		else
			out.append(LocalName(reg));
		done = end;
	}
	out.append(text.substr(done));
	return out;
}

/*
FieldMask

The bits of the condition register that belong to the fields in the set.
*/
static uint32_t
FieldMask(const registerSet_t &set)
{
	uint32_t mask = 0;
	for (int field = 0; field < NUM_CR; field++)
		if (set[static_cast<size_t>(FIRST_CR + field)])
			mask |= 0xF0000000u >> (4 * field);
	return mask;
}

/*
Copies

Assignments for a set of registers: from the locals to ctx, or back. Of the condition register only the
fields in the set are touched, unless `wholeFields` says that nobody needs the others.
*/
static std::string
Copies(const registerSet_t &set, bool toContext, bool wholeFields)
{
	std::string out;
	for (int reg = 0; reg < NUM_REGISTERS; reg++)
	{
		if (!set[static_cast<size_t>(reg)] || (reg >= FIRST_CR && reg < FIRST_CR + NUM_CR))
			continue;
		out += toContext ? ContextName(reg) + " = " + LocalName(reg) : LocalName(reg) + " = " + ContextName(reg);
		out += "; ";
		totals.copies++;
	}
	const uint32_t mask = FieldMask(set);
	if (mask)
	{
		const std::string to = toContext ? ContextName(REG_CR_WORD) : LocalName(REG_CR_WORD);
		const std::string from = toContext ? LocalName(REG_CR_WORD) : ContextName(REG_CR_WORD);
		char text[120];
		if (wholeFields || mask == ~0u)
			snprintf(text, sizeof(text), "%s = %s; ", to.c_str(), from.c_str());
		else
			snprintf(text, sizeof(text), "%s = (%s & 0x%08Xu) | (%s & 0x%08Xu); ", to.c_str(), to.c_str(), ~mask, from.c_str(), mask);
		out += text;
		totals.copies++;
	}
	if (!out.empty())
		out.pop_back();
	return out;
}

// One spelled out vector instruction and what takes its place. In `from`, VR stands for any vector
// register and ANY for any text without a brace or a semicolon; in `to`, $1, $2... are what they
// stood for, in order.
struct vectorForm_t
{
	const char *from;
	const char *to;
};

static const vectorForm_t vectorForms[] = {
	// vperm: 16 bytes picked out of A and B by the low five bits of each byte of C
	{"{ uint8_t* a = (uint8_t*)&VR; uint8_t* b = (uint8_t*)&VR; uint8_t* c = (uint8_t*)&VR; uint8_t* d = (uint8_t*)&VR; uint8_t tmp[16]; "
	 "for (int i = 0; i < 16; i++) { uint8_t sel = c[i] & 0x1F; tmp[i] = (sel < 16) ? a[sel] : b[sel - 16]; } memcpy(d, tmp, 16); }",
		"Vec_Permute(&$4, &$1, &$2, &$3);"},
	// vsldoi: 16 of the 32 bytes of A and B, from byte n on
	{"{ uint8_t tmp[32]; memcpy(tmp, &VR, 16); memcpy(tmp+16, &VR, 16); memcpy(&VR, tmp + ANY, 16); }", "Vec_ShiftBytes(&$3, &$1, &$2, $4);"},
	// vspltw: one word four times
	{"{ uint32_t* d = (uint32_t*)&VR; uint32_t val = ((uint32_t*)&VR)[ANY]; d[0] = d[1] = d[2] = d[3] = val; }", "Vec_SplatWord(&$1, &$2, $3);"},
	// vmrghw, vmrglw: words of A and B in turn, from the first or the second half
	{"{ uint32_t* d=(uint32_t*)&VR; uint32_t* a=(uint32_t*)&VR; uint32_t* b=(uint32_t*)&VR; uint32_t t[4]; "
	 "t[0]=a[0]; t[1]=b[0]; t[2]=a[1]; t[3]=b[1]; memcpy(d, t, 16); }",
		"Vec_MergeHighWords(&$1, &$2, &$3);"},
	{"{ uint32_t* d=(uint32_t*)&VR; uint32_t* a=(uint32_t*)&VR; uint32_t* b=(uint32_t*)&VR; uint32_t t[4]; "
	 "t[0]=a[2]; t[1]=b[2]; t[2]=a[3]; t[3]=b[3]; memcpy(d, t, 16); }",
		"Vec_MergeLowWords(&$1, &$2, &$3);"},
	// vor, vxor, vand, vandc, vsel
	{"{ uint64_t* d = (uint64_t*)&VR; uint64_t* a = (uint64_t*)&VR; uint64_t* b = (uint64_t*)&VR; d[0] = a[0] | b[0]; d[1] = a[1] | b[1]; }",
		"Vec_Or(&$1, &$2, &$3);"},
	{"{ uint64_t* d = (uint64_t*)&VR; uint64_t* a = (uint64_t*)&VR; uint64_t* b = (uint64_t*)&VR; d[0] = a[0] ^ b[0]; d[1] = a[1] ^ b[1]; }",
		"Vec_Xor(&$1, &$2, &$3);"},
	{"{ uint64_t* d=(uint64_t*)&VR; uint64_t* a=(uint64_t*)&VR; uint64_t* b=(uint64_t*)&VR; for(int i=0;i<2;i++) d[i]=a[i]&b[i]; }",
		"Vec_And(&$1, &$2, &$3);"},
	{"{ uint64_t* d=(uint64_t*)&VR; uint64_t* a=(uint64_t*)&VR; uint64_t* b=(uint64_t*)&VR; d[0]=a[0]&~b[0]; d[1]=a[1]&~b[1]; }",
		"Vec_AndNot(&$1, &$2, &$3);"},
	{"{ uint64_t* d=(uint64_t*)&VR; uint64_t* a=(uint64_t*)&VR; uint64_t* b=(uint64_t*)&VR; uint64_t* c=(uint64_t*)&VR; "
	 "d[0]=(a[0]&~c[0])|(b[0]&c[0]); d[1]=(a[1]&~c[1])|(b[1]&c[1]); }",
		"Vec_Select(&$1, &$2, &$3, &$4);"},
	// vspltisw and the like: a small number in every word
	{"{ uint32_t v[4]; for(int i=0;i<4;i++) v[i]=(uint32_t)(int32_t)ANY; ppu_vstu4(&VR,v); }", "Vec_SplatSigned(&$2, $1);"},
	// vadduwm, vsubuwm
	{"{ const uint8_t* a=(const uint8_t*)&VR; const uint8_t* b=(const uint8_t*)&VR; uint8_t d[16]; for(int i=0;i<4;i++){ uint32_t x=0,y=0; "
	 "for(int k=0;k<4;k++){ x=(uint32_t)((x<<8)|a[i*4+k]); y=(uint32_t)((y<<8)|b[i*4+k]); } uint32_t r=(uint32_t)(x+y); "
	 "for(int k=0;k<4;k++) d[i*4+k]=(uint8_t)(r>>(8*(4-1-k))); } memcpy(&VR, d, 16); }",
		"Vec_AddWords(&$3, &$1, &$2);"},
	{"{ const uint8_t* a=(const uint8_t*)&VR; const uint8_t* b=(const uint8_t*)&VR; uint8_t d[16]; for(int i=0;i<4;i++){ uint32_t x=0,y=0; "
	 "for(int k=0;k<4;k++){ x=(uint32_t)((x<<8)|a[i*4+k]); y=(uint32_t)((y<<8)|b[i*4+k]); } uint32_t r=(uint32_t)(x-y); "
	 "for(int k=0;k<4;k++) d[i*4+k]=(uint8_t)(r>>(8*(4-1-k))); } memcpy(&VR, d, 16); }",
		"Vec_SubtractWords(&$3, &$1, &$2);"},
	// lvx, stvx: 16 bytes at an address rounded down to 16
	{"{ uint64_t ea = (ANY) & ~0xFULL; vm_raw_ld16(&VR, ea); }", "Vec_Load(&$2, guestMemory, $1);"},
	{"{ uint64_t ea = (ANY) & ~0xFULL; vm_raw_st16(ea, &VR); }", "Vec_Store(guestMemory, $1, &$2);"},
	// lvlx, lvrx: the bytes from the address to the end of its 16, or from their start to the address
	{"{ uint64_t ea = ANY; uint32_t sh = (uint32_t)(ea & 0xF); uint8_t* m = vm_base + (uint32_t)(ea & ~0xFULL); uint8_t* d = (uint8_t*)&VR; "
	 "for (int i = 0; i < 16; i++) d[i] = (sh + (uint32_t)i < 16) ? m[sh + i] : 0; }",
		"Vec_LoadLeft(&$2, guestMemory, $1);"},
	{"{ uint64_t ea = ANY; uint32_t sh = (uint32_t)(ea & 0xF); uint8_t* m = vm_base + (uint32_t)(ea & ~0xFULL); uint8_t* d = (uint8_t*)&VR; "
	 "for (int i = 0; i < 16; i++) d[i] = ((uint32_t)i >= 16u - sh) ? m[i - (int)(16u - sh)] : 0; }",
		"Vec_LoadRight(&$2, guestMemory, $1);"},
	// lvsl: the shuffle that shifts by the low four bits of an address
	{"{ uint8_t b = (uint8_t)((ANY) & 0xF); for (int i = 0; i < 16; i++) ((uint8_t*)&VR)[i] = b + i; }", "Vec_ShiftLeftControl(&$2, $1);"},
};

/*
MatchForm

Whether `text` is the vector instruction `form`. Fills in what VR and ANY stood for.
*/
static bool
MatchForm(std::string_view text, std::string_view form, std::vector<std::string> &parts)
{
	parts.clear();
	size_t t = 0, f = 0;
	while (f < form.size())
	{
		if (StartsWith(form.substr(f), "VR"))
		{
			if (!StartsWith(text.substr(std::min(t, text.size())), "ctx->vr["))
				return false;
			const size_t end = text.find(']', t);
			parts.emplace_back(text.substr(t, end + 1 - t));
			t = end + 1;
			f += 2;
		}
		else if (StartsWith(form.substr(f), "ANY"))
		{
			// up to where the rest of the form can go on; addresses have balanced parentheses
			f += 3;
			const std::string_view next = form.substr(f, form.find_first_of("VA", f) - f);
			const size_t end = text.find(next, t);
			if (end == std::string_view::npos)
				return false;
			const std::string_view part = text.substr(t, end - t);
			if (part.empty() || part.find_first_of(";{}") != std::string_view::npos)
				return false;
			parts.emplace_back(part);
			t = end;
		}
		else
		{
			if (t >= text.size() || text[t] != form[f])
				return false;
			t++;
			f++;
		}
	}
	return t == text.size();
}

/*
ShortenVector

Replaces a spelled out vector instruction, if the line is one we know.
*/
static void
ShortenVector(std::string &text)
{
	if (text.find("ctx->vr[") == std::string::npos || text.empty() || text[0] != '{')
		return;
	std::vector<std::string> parts;
	for (const vectorForm_t &form : vectorForms)
	{
		if (!MatchForm(text, form.from, parts))
			continue;
		std::string out;
		for (const char *p = form.to; *p; p++)
		{
			if (*p == '$')
				out += parts[static_cast<size_t>(*++p - '1')];
			else
				out += *p;
		}
		text = out;
		totals.vectorOps++;
		return;
	}
}

/*
NameAccess

Renames the loads and stores of a line whose address is a register and a fixed distance, so that
ppu_memory_ops.h gets the two apart: "vm_read32(ctx->gpr[9] + 0x4)" becomes "vm_read32_at(ctx->gpr[9], 0x4)".
Addresses off the stack pointer, and loads off the table of contents, get the plain forms: nothing
about them can be special.
*/
static void
NameAccess(std::string &text)
{
	constexpr std::string_view registerStart = "ctx->gpr[";
	for (size_t at = text.find("vm_"); at != std::string::npos; at = text.find("vm_", at + 3))
	{
		const bool isRead = text.compare(at, 7, "vm_read") == 0;
		if (!isRead && text.compare(at, 8, "vm_write") != 0)
			continue;
		const size_t sizeAt = at + (isRead ? 7 : 8);
		const size_t open = text.find('(', sizeAt);
		if (open == std::string::npos || text.compare(open + 1, registerStart.size(), registerStart) != 0)
			continue;
		const size_t numberAt = open + 1 + registerStart.size();
		const size_t close = text.find(']', numberAt);
		if (close == std::string::npos || text.compare(close, 4, "] + ") != 0)
			continue;
		// The distance is a hexadecimal number, and the address ends after it.
		const size_t distanceAt = close + 4;
		const size_t digitsAt = distanceAt + (text[distanceAt] == '-' ? 1 : 0);
		if (text.compare(digitsAt, 2, "0x") != 0)
			continue;
		const size_t distanceEnd = text.find_first_not_of("0123456789ABCDEFabcdef", digitsAt + 2);
		if (distanceEnd == std::string::npos || text[distanceEnd] != (isRead ? ')' : ','))
			continue;

		const std::string number = text.substr(numberAt, close - numberAt);
		const std::string size = text.substr(sizeAt, open - sizeAt);
		const bool plain = number == "1" || (isRead && number == "2");
		text.replace(close + 1, 3, ", ");
		text.replace(at, open - at, (plain ? isRead ? "vm_plain_read" : "vm_plain_write" : isRead ? "vm_read"
																								  : "vm_write") +
										size + (plain ? "" : "_at"));
		totals.plainAccesses += plain ? 1 : 0;
	}
}

/*
ParseFunction

Takes the function's lines apart. It stays as the translator wrote it if one does not fit.
*/
static void
ParseFunction(function_t &function, const std::unordered_map<std::string, int> &functionIndex)
{
	totals.functions++;
	std::vector<codeLine_t> &lines = function.lines;
	std::unordered_map<std::string, int> labels;
	lines.reserve(function.body.size());
	const auto giveUp = [&](const char *why, const std::string &line)
	{
		Fail(function.name, why, line);
		totals.leftAlone++;
		lines.clear();
	};

	bool sawSnapshot = false;
	for (std::string_view text : function.body)
	{
		while (!text.empty() && (text.front() == ' ' || text.front() == '\t'))
			text.remove_prefix(1);
		while (!text.empty() && text.back() == ' ')
			text.remove_suffix(1);
		if (text.empty())
			continue;
		if (text == "PPU_MM_SNAP")
		{
			sawSnapshot = true;
			continue;
		}
		codeLine_t line;
		line.text = text;
		if (EndsWith(text, ":") && StartsWith(text, "loc_"))
		{
			line.kind = LINE_LABEL;
			labels[line.text.substr(0, line.text.size() - 1)] = static_cast<int>(lines.size());
		}
		else
		{
			ShortenVector(line.text);
			NameAccess(line.text);
			FoldOverflow(line.text);
		}
		lines.push_back(std::move(line));
	}
	if (!sawSnapshot || lines.empty())
		return giveUp("no memory snapshot", "");

	for (codeLine_t &line : lines)
	{
		const char *why = Classify(line, labels, functionIndex);
		if (why)
			return giveUp(why, line.text);
		constexpr std::string_view returnsTo = "ctx->lr = ";
		if (line.kind == LINE_CALL && StartsWith(line.text, returnsTo))
		{
			const auto shown = shownRegisters.find(line.text.substr(returnsTo.size(), 10));
			if (shown != shownRegisters.end())
				line.shown = shown->second;
		}
		if (line.kind == LINE_CALL || line.kind == LINE_CALL_EXIT || line.kind == LINE_SWITCH)
			continue;
		NoteRegisters(line);
		if (!NoteFields(line))
			return giveUp("unknown use of the condition register", line.text);
		NoteSaved(line);
		line.kills &= ~line.reads;
		function.written |= line.writes;
	}
	if (GoesOn(lines.back()))
		return giveUp("goes on after its end", lines.back().text);
	function.converted = true;
}

/*
MarkReplaced

`out` ends with the first line of a function that our own code takes the place of. The linker leads its
callers there, but it only sees calls that are still calls: a small function gets inlined into callers in
the same file long before. A weak function may be another one in the end, so the compiler keeps the calls.
*/
static void
MarkReplaced(std::string &out)
{
	const size_t start = out.rfind("void func_");
	if (start != std::string::npos)
		out.insert(start, "__attribute__((weak)) ");
}

/*
WriteFunction

Appends the converted lines to `out`, or the translator's when the function stays as it was.
*/
static void
WriteFunction(const std::vector<function_t> &functions, function_t &function, std::string &out)
{
	if (!function.converted)
	{
		for (const std::string_view &old : function.body)
			(out += old) += '\n';
		return;
	}
	const std::vector<codeLine_t> &lines = function.lines;
	FindDirty(functions, function);
	FindLive(functions, function);

	// Every register the function names gets a local. The ones needed from the start are read from ctx.
	registerSet_t used = function.written;
	for (const codeLine_t &line : lines)
		used |= line.reads | line.liveOut;
	used = WithIdleFields(used);
	const registerSet_t atStart = WithIdleFields(LiveBefore(functions, function, lines[0]));
	out += "    PPU_MM_SNAP\n";
	const auto declare = [&](int reg, bool isUsed, bool needed)
	{
		if (!isUsed && !needed)
			return;
		((out += "    ") += LocalType(reg)) += ' ';
		out += LocalName(reg);
		if (needed)
			(out += " = ") += ContextName(reg);
		else
			out += reg >= FIRST_VR && reg < FIRST_CR ? " = {}" : " = 0";
		out += ";\n";
	};
	for (int reg = 0; reg < NUM_REGISTERS; reg++)
		if (reg < FIRST_CR || reg >= FIRST_CR + NUM_CR)
			declare(reg, used[static_cast<size_t>(reg)], atStart[static_cast<size_t>(reg)]);
	declare(REG_CR_WORD, FieldMask(used) != 0, FieldMask(atStart) != 0);
	for (int n = 0; n < 32; n++)
		if (function.written[static_cast<size_t>(FIRST_SAVED_FPR + n)])
			out += "    double savedFpr" + std::to_string(n) + " = 0;\n";

	const auto addCopies = [&](const registerSet_t &set, bool toContext, bool wholeFields)
	{
		const std::string copies = Copies(set, toContext, wholeFields);
		if (!copies.empty())
			((out += "        ") += copies) += '\n';
	};
	for (const codeLine_t &line : lines)
	{
		if (line.dropped)
		{
			totals.droppedSaves++;
			continue;
		}
		switch (line.kind)
		{
			case LINE_LABEL:
				(out += line.text) += '\n';
				break;
			case LINE_CALL:
			{
				addCopies(StoredBefore(functions, function, line), true, false);
				((out += "        ") += line.text) += '\n';
				contract_t helper;
				const registerSet_t &changes = ContractOf(functions, line, helper).changes;
				const registerSet_t needed = WithIdleFields(line.liveOut);
				addCopies(needed & changes, false, FieldMask(needed & ~changes) == 0);
				break;
			}
			case LINE_CALL_EXIT:
			{
				addCopies(StoredBefore(functions, function, line), true, false);
				std::string text = line.text;
				const std::string copies = Copies(StoredAfter(function, line), true, false);
				if (!copies.empty())
					text.insert(text.find(" return;"), ' ' + copies);
				((out += "        ") += text) += '\n';
				break;
			}
			case LINE_EXIT:
				addCopies(StoredBefore(functions, function, line), true, false);
				((out += "        ") += line.text) += '\n';
				break;
			case LINE_SWITCH:
			{
				// The copies go to the ways out of the function only.
				const std::string copies = Copies(StoredBefore(functions, function, line), true, false);
				constexpr std::string_view unlisted = " default: ", goesOnIn = "{ g_trampoline_fn = ";
				std::string text = line.text;
				for (size_t at = text.find(goesOnIn); at != std::string::npos; at = text.find(goesOnIn, at + copies.size() + 4))
					text.insert(at + 2, copies + ' ');
				const size_t at = text.rfind(unlisted);
				text.replace(at, text.size() - at, " default: { " + copies + " ppu_UnlistedJump(ctx); ps3_indirect_call(ctx); return; } } return;");
				const size_t open = text.find('{');
				((out += "        ") += WithLocals(std::string_view(text).substr(0, open))) += text.substr(open);
				out += '\n';
				break;
			}
			case LINE_EXIT_IF:
			{
				const std::string copies = Copies(StoredBefore(functions, function, line), true, false);
				(out += "        ") += WithLocals(std::string_view(line.text).substr(0, line.exitAt));
				((((out += "{ ") += copies) += ' ') += line.text.substr(line.exitAt)) += " }\n";
				break;
			}
			default:
				((out += "        ") += WithLocals(line.text)) += '\n';
				break;
		}
	}
}

/*
ReadFile

The whole file. Ends the program when it cannot be read.
*/
static std::string
ReadFile(const fs::path &path)
{
	std::ifstream in(path, std::ios::binary);
	if (!in)
	{
		fprintf(stderr, "cannot read %s\n", path.c_str());
		exit(1);
	}
	return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

/*
WriteIfChanged

Writes the file unless it has these contents already: the compiler then has nothing to do for it.
*/
static void
WriteIfChanged(const fs::path &path, const std::string &text)
{
	if (fs::exists(path) && fs::file_size(path) == text.size() && ReadFile(path) == text)
		return;
	std::ofstream file(path, std::ios::binary);
	file << text;
	if (!file.good())
	{
		fprintf(stderr, "cannot write %s\n", path.c_str());
		totals.failed = true;
	}
}

// One file of translated code: its text, and in turn what is between functions and which function.
struct file_t
{
	fs::path name;
	std::string text;
	std::vector<std::string> between; // one more than there are functions: the last is the file's end
	int firstFunction = 0; // its functions are in a row in the program's list
};

/*
SplitFile

Finds the functions in one translated file and appends them to the program's.
*/
static void
SplitFile(file_t &file, std::vector<function_t> &functions)
{
	file.firstFunction = static_cast<int>(functions.size());
	file.between.emplace_back();
	bool inFunction = false;
	const std::string_view all = file.text;
	for (size_t at = 0; at < all.size();)
	{
		size_t end = all.find('\n', at);
		if (end == std::string_view::npos)
			end = all.size();
		const std::string_view line = all.substr(at, end - at);
		at = end + 1;
		if (inFunction && line != "}")
		{
			functions.back().body.push_back(line);
			continue;
		}
		inFunction = false;
		const bool startsFunction = StartsWith(line, "void func_") && EndsWith(line, "(ppu_context* ctx) {");
		if (startsFunction && file.between.size() == 1)
		{
			// After the translator's own definitions, which it replaces.
			file.between.back() += "#include \"ppu_memory_ops.h\"   /* mnc: how converted code reads and writes memory */\n";
		}
		(file.between.back() += line) += '\n';
		if (StartsWith(line, "#include \"ppu_vmx.h\""))
			file.between.back() += "#include \"ppu_vector_ops.h\"   /* mnc: ppu_registers.cpp's calls */\n";
		if (startsFunction)
		{
			functions.emplace_back();
			functions.back().name = line.substr(5, line.find('(') - 5);
			file.between.emplace_back();
			inFunction = true;
		}
	}
}

/*
ForAll

Calls `work` for 0 to count - 1, on several threads.
*/
template <typename work_t>
static void
ForAll(size_t count, unsigned int threads, const work_t &work)
{
	std::atomic<size_t> next{0};
	std::vector<std::thread> running;
	for (unsigned int i = 0; i < threads; i++)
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
ReplacedFunctions

The names of the functions that the build files in `folder` put our own code in place of.
*/
static std::vector<std::string>
ReplacedFunctions(const fs::path &folder)
{
	std::vector<std::string> names;
	constexpr std::string_view option = "--wrap=_Z13";
	for (const fs::directory_entry &entry : fs::directory_iterator(folder))
	{
		if (entry.path().extension() != ".cmake")
			continue;
		const std::string text = ReadFile(entry.path());
		for (size_t at = text.find(option); at != std::string::npos; at = text.find(option, at + 1))
			names.push_back(text.substr(at + option.size(), 13));
	}
	return names;
}

/*
WriteContracts

The list for compare_functions.sh: address, whether other functions leave for it, idle, reads,
changes, clobbers, wanted. Sets are two numbers: registers 0 to 63, and from 64 on. Address 0 is any call out of
the program.
*/
static void
WriteContracts(const fs::path &path, const std::vector<function_t> &functions)
{
	std::string out;
	const registerSet_t low(~0ull);
	const auto add = [&](const std::string &address, bool continues, const contract_t &contract)
	{
		out += address + (continues ? " 1" : " 0");
		for (const registerSet_t *set : {&contract.idle, &contract.reads, &contract.changes, &contract.clobbers, &contract.wanted})
		{
			char text[60];
			snprintf(text, sizeof(text), " %llX %llX", (*set & low).to_ullong(), (*set >> 64 & low).to_ullong());
			out += text;
		}
		out += '\n';
	};
	add("00000000", false, OutsideCalls());
	for (const function_t &function : functions)
		add(function.name.substr(5), function.continues, function.contract);
	WriteIfChanged(path, out);
}

int
main(int argc, char **argv)
{
	std::vector<std::string> arguments;
	std::vector<std::string> replaced;
	bool keepSaves = false;
	std::vector<std::pair<unsigned int, unsigned int>> openRanges;
	for (int i = 1; i < argc; i++)
	{
		if (std::string_view(argv[i]) == "--replaced" && i + 1 < argc)
			replaced = ReplacedFunctions(argv[++i]);
		else if (std::string_view(argv[i]) == "--open" && i + 1 < argc)
		{
			unsigned int first = 0, last = 0;
			if (sscanf(argv[++i], "%X:%X", &first, &last) != 2)
			{
				fprintf(stderr, "--open takes <first address>:<last address>, not %s\n", argv[i]);
				return 1;
			}
			openRanges.emplace_back(first, last);
		}
		else if (std::string_view(argv[i]) == "--keep-saves")
			keepSaves = true;
		else if (std::string_view(argv[i]) == "--shown" && i + 1 < argc)
		{
			unsigned int address = 0, reg = 32;
			if (sscanf(argv[++i], "%X:%u", &address, &reg) != 2 || reg > 31)
			{
				fprintf(stderr, "--shown takes <address in hex>:<register>, not %s\n", argv[i]);
				return 1;
			}
			char name[12];
			snprintf(name, sizeof(name), "0x%08X", address);
			shownRegisters[name].set(reg);
		}
		else
			arguments.emplace_back(argv[i]);
	}
	if (arguments.size() < 2)
	{
		fprintf(stderr, "usage: ppu_registers <translated folder> <output folder> [--replaced <folder>] [--shown <address>:<n>]... [--keep-saves] [threads]\n");
		return 1;
	}
	const fs::path from = arguments[0], to = arguments[1];
	const unsigned int threads = std::max(1u, arguments.size() > 2 ? static_cast<unsigned int>(atoi(arguments[2].c_str())) : std::thread::hardware_concurrency());
	fs::create_directories(to);

	std::vector<file_t> files;
	std::vector<function_t> functions;
	for (const fs::directory_entry &entry : fs::directory_iterator(from))
	{
		if (!entry.is_regular_file())
			continue;
		const fs::path name = entry.path().filename();
		if (!StartsWith(name.string(), "ppu_recomp_") || name.extension() != ".cpp")
		{
			WriteIfChanged(to / name, ReadFile(entry.path()));
			continue;
		}
		files.emplace_back();
		files.back().name = name;
		files.back().text = ReadFile(entry.path());
	}
	// Not before all are read: the functions' lines point into the text.
	for (file_t &file : files)
		SplitFile(file, functions);

	std::unordered_map<std::string, int> functionIndex;
	for (size_t i = 0; i < functions.size(); i++)
		functionIndex[functions[i].name] = static_cast<int>(i);
	for (const std::string &name : replaced)
	{
		const auto found = functionIndex.find(name);
		if (found == functionIndex.end())
		{
			fprintf(stderr, "%s is replaced, but not in the program\n", name.c_str());
			return 1;
		}
		functions[static_cast<size_t>(found->second)].replaced = true;
	}
	ForAll(functions.size(), threads, [&](size_t i)
		{ ParseFunction(functions[i], functionIndex); });
	for (const function_t &function : functions)
		for (const codeLine_t &line : function.lines)
			for (const int tail : line.tails)
				functions[static_cast<size_t>(tail)].continues = true;
	for (function_t &function : functions)
	{
		const unsigned long address = strtoul(function.name.c_str() + 5, nullptr, 16);
		for (const auto &[first, last] : openRanges)
			function.open = function.open || (address >= first && address <= last);
	}
	FindContracts(functions, keepSaves, threads);

	ForAll(files.size(), threads, [&](size_t i)
		{
		const file_t &file = files[i];
		std::string out;
		out.reserve( file.text.size() );
		for( size_t k = 0; k < file.between.size(); k++ )
		{
			out += file.between[k];
			if (k + 1 == file.between.size())
				break;
			function_t &function = functions[static_cast<size_t>(file.firstFunction) + k];
			if (function.replaced)
				MarkReplaced(out);
			WriteFunction(functions, function, out);
		}
		WriteIfChanged( to / file.name, out ); });
	WriteContracts(to / "ppu_contracts.txt", functions);
	printf("%d functions, %d left as they were, %d vector instructions shortened, %d plain loads and stores, %d saves dropped, %d copies\n",
		totals.functions.load(), totals.leftAlone.load(), totals.vectorOps.load(), totals.plainAccesses.load(),
		totals.droppedSaves.load(), totals.copies.load());
	return totals.failed ? 1 : 0;
}
