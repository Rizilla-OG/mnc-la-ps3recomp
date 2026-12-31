/*
ppu_registers.h: what ppu_registers.cpp (reads and writes the translated code) and
register_contracts.cpp (looks at the whole program) share.
*/

#pragma once

#include <bitset>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

// The registers, as bits of a registerSet_t. First those that have a place in ctx: 32 of each kind,
// the eight fields of the condition register one by one, and three single ones.
constexpr int FIRST_GPR = 0;
constexpr int FIRST_FPR = 32;
constexpr int FIRST_VR = 64;
constexpr int FIRST_CR = 96; // field 0 is the top four bits of ctx->cr
constexpr int NUM_CR = 8;
constexpr int REG_XER = 104; // only its carry bit, see FoldOverflow
constexpr int REG_CTR = 105;
constexpr int REG_VSCR = 106;
constexpr int NUM_REGISTERS = 107;
// Then the translator's locals _cs_0 to _cs_31, a function's copy of a register that it has to give back
constexpr int FIRST_SAVED = 107;
// and the condition fields once more, for "all of ctx->cr into a register". A function does that at
// its start to save the fields it has to give back; the others hold nothing of meaning then. So a
// field that is only read this way is not asked of the caller.
constexpr int FIRST_IDLE_CR = 139;
// and our own copies of saved float registers, see KeepFloats
constexpr int FIRST_SAVED_FPR = 147;
constexpr int NUM_BITS = 179;

typedef std::bitset<NUM_BITS> registerSet_t;

// What a line does to the flow of control and to ctx.
enum lineKind_t
{
	LINE_PLAIN, // works on registers and memory, goes on to the next line
	LINE_LABEL, // "loc_XXXXXXXX:"
	LINE_GOTO, // always jumps
	LINE_BRANCH, // jumps on a condition
	LINE_EXIT, // always leaves the function
	LINE_EXIT_IF, // leaves the function on a condition
	LINE_CALL, // somebody else sees and changes ctx, then on to the next line
	LINE_CALL_EXIT, // the same, but the function is over after it
	LINE_SWITCH // a jump table: jumps, or for a target it does not list calls and leaves
};

constexpr int FIRST_KEPT = 14; // gpr and fpr 14 to 31 are those that every function has to give back

// Whom a line calls or goes on in, when it is no function of the program.
constexpr int CALLEE_NONE = -1;
constexpr int CALLEE_OUTSIDE = -2; // a function pointer, an imported function, the system
constexpr int CALLEE_HELPER = -3; // a helper of the translator's that touches the registers the line names

// One line of a function's body, and what the analysis knows about it.
struct codeLine_t
{
	std::string text; // without indentation
	lineKind_t kind = LINE_PLAIN;
	bool pure = false; // it only works out registers: without a use for them the line is not needed
	bool dropped = false; // not written: it saves a register nobody reads back from there
	int savedCopy = -1; // n for "uint64_t _cs_n = ctx->gpr[n];"
	int restores = -1; // n for "ctx->gpr[n] = _cs_n;"
	int saves = -1; // n for a store of gpr n in the stack frame, at saveOffset from r1
	int floatSaves = -1; // the same for fpr n, one of those a function has to give back
	int floatRestores = -1; // n for a load of such an fpr from the stack frame, at saveOffset from r1
	int64_t saveOffset = 0;
	bool stackMoves = false; // changes r1 by stackStep
	int64_t stackStep = 0; // bytes
	int callee = CALLEE_NONE; // LINE_CALL: index in the program's functions, or one of the above
	registerSet_t shown; // LINE_CALL: registers that our own code behind this call looks at, whatever the rules say
	std::vector<int> tails; // functions it leaves this one for (index in the program's functions)
	std::vector<int> targets; // lines it can jump to
	size_t exitAt = 0; // LINE_EXIT_IF: where the conditional statement starts in text
	registerSet_t reads; // registers it may read
	registerSet_t writes; // registers it may change
	registerSet_t kills; // registers it sets as a whole, whatever they were before
	registerSet_t dirtyIn; // registers whose local may be newer than ctx when it starts
	registerSet_t liveOut; // registers needed after it
};

// What a function and those who call it can count on.
struct contract_t
{
	registerSet_t idle; // condition fields it reads at the start without caring for them, see FIRST_IDLE_CR
	registerSet_t reads; // has to be right in ctx when the function starts
	registerSet_t changes; // may have another value when it is over
	registerSet_t clobbers; // its place in ctx may be wrong afterwards, even if the register is as before
	registerSet_t wanted; // has to be right in ctx when it is over: somebody reads it there
};

struct function_t
{
	std::string name; // func_XXXXXXXX
	std::vector<std::string_view> body; // the translator's lines, for one that cannot be converted
	std::vector<codeLine_t> lines;
	bool converted = false; // false: it stays as the translator wrote it, and works on ctx only
	bool continues = false; // another function leaves for it: it may be the rest of that one
	bool replaced = false; // our own code takes its place for its callers
	bool open = false; // everything goes through ctx, as if nothing was known about it (--open)
	registerSet_t written; // registers its own lines may change
	contract_t contract;
};

// Whether the next line can come after this one.
bool GoesOn(const codeLine_t &line);

// The contract of whatever a call leads to. `helper` is filled for CALLEE_HELPER.
const contract_t &ContractOf(const std::vector<function_t> &functions, const codeLine_t &line, contract_t &helper);

// The contract of every call that leads out of the known program.
const contract_t &OutsideCalls();

// Condition fields that are only read as part of the whole become ordinary ones.
registerSet_t WithIdleFields(const registerSet_t &set);

// What has to be right in ctx when the function leaves in this line.
registerSet_t NeededAtExit(const std::vector<function_t> &functions, const function_t &function, const codeLine_t &line);

// Works out every function's contract, and which saves can go, unless `keepSaves`. `threads` is how many to use.
void FindContracts(std::vector<function_t> &functions, bool keepSaves, unsigned int threads);

// With the contracts known: fills in dirtyIn and liveOut (what is needed in the locals).
void FindDirty(const std::vector<function_t> &functions, function_t &function);
void FindLive(const std::vector<function_t> &functions, function_t &function);

// Which locals a line needs, from what is needed after it.
registerSet_t LiveBefore(const std::vector<function_t> &functions, const function_t &function, const codeLine_t &line);

// What a line that leaves the function, or calls another, brings up to date in ctx before it.
registerSet_t StoredBefore(const std::vector<function_t> &functions, const function_t &function, const codeLine_t &line);
// Registers that have to be written to ctx after a line that calls and leaves.
registerSet_t StoredAfter(const function_t &function, const codeLine_t &line);
