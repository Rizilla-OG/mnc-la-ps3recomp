// mnc: online play, the window for signing in, for making an account and for the name of a new friend.
//
// The pause menu (mnc_graphics_menu.cpp) opens it. The game has no page for typing a text, and the console's own
// on-screen keyboard is not there either, so the window is ours: a picture that the renderer lays over the darkened
// game (rsx_vulkan_backend_show_panel). While it is open the game sees a pad that nobody touches (cellPad_set_dialog),
// and stays in its pause menu.
//
// Two ways to type. A keyboard: letters go to the marked field, Return to the next one and at the last one sends
// everything, Escape closes the window, Ctrl+V pastes. A pad: the window shows a keyboard of its own. The cross pad
// picks a key and X presses it, square deletes, triangle is shift, L1 and R1 change the field, START sends, circle
// closes the window.
//
// Passwords. They only show as dots, are wiped from memory with the window, and go nowhere but to the account
// (mnc_online_account.cpp), which sends them to the server through TLS.
//
// The window has a thread of its own while it is open. It draws a new picture when something has changed.

#include "mnc_sign_in_form.h"

#include "mnc_online_account.h"
#include "mnc_online_friends.h"
#include "mnc_picture.h"

#include <cellPad.h>
#include <rsx_vulkan_backend.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace
{

using Clock = std::chrono::steady_clock;

// ---- the keyboard in the window ----

constexpr int KeyColumns = 10;
constexpr int KeyRows = 4;
constexpr int WideKeys = 5; // in the row below, each two columns wide

using KeyPage = std::array<std::string_view, KeyRows>;
constexpr KeyPage LetterKeys = {"1234567890", "qwertyuiop", "asdfghjkl-", "zxcvbnm_.@"};
constexpr KeyPage SignKeys = {"1234567890", "!\"#$%&'()*", "+,/:;<=>?[", "\\]^`{|}~-_"};

enum class WideKey
{
	Shift,
	Signs,
	Space,
	Delete,
	Next
};

// How long a direction or square is held before it repeats, and how fast then.
constexpr std::chrono::milliseconds RepeatStart(400);
constexpr std::chrono::milliseconds RepeatStep(90);
constexpr std::chrono::milliseconds Tick(8); // between two looks at the pad

constexpr uint16_t Directions = CELL_PAD_CTRL_UP | CELL_PAD_CTRL_DOWN | CELL_PAD_CTRL_LEFT | CELL_PAD_CTRL_RIGHT;

// ---- sizes in pixels of a frame that is 1440 high, and colours ----

constexpr int PanelWidth = 1140;
constexpr int Margin = 50;
constexpr int InnerWidth = PanelWidth - 2 * Margin;
constexpr int TitleBaseline = 78;
constexpr float TitleSize = 54.0f;
constexpr int FieldsTop = 112;
constexpr int FieldStep = 118; // from one field to the next
constexpr int FieldBoxTop = 36; // from the field's label to its box
constexpr int FieldBoxHeight = 66;
constexpr float LabelSize = 30.0f;
constexpr float TextSize = 40.0f;
constexpr int MessageHeight = 86; // two lines
constexpr float MessageSize = 32.0f;
constexpr int KeyHeight = 64;
constexpr int KeyGap = 8;
constexpr float KeySize = 36.0f;
constexpr int HintHeight = 92; // two lines
constexpr float HintSize = 27.0f;

constexpr Color PanelColor = {0.05f, 0.06f, 0.08f, 0.95f};
constexpr Color WhiteColor = {1.0f, 1.0f, 1.0f, 1.0f};
constexpr Color GreyColor = {0.66f, 0.69f, 0.74f, 1.0f};
constexpr Color BoxColor = {0.14f, 0.16f, 0.20f, 1.0f};
constexpr Color MarkColor = {0.98f, 0.80f, 0.30f, 1.0f}; // where the player is
constexpr Color MarkedTextColor = {0.05f, 0.06f, 0.08f, 1.0f};
constexpr Color ProblemColor = {1.0f, 0.52f, 0.42f, 1.0f};

// ---- the window ----

struct Field
{
	const char *label = "";
	bool isSecret = false;
	SecretText text;
};

// What the picture shows. A copy, so that drawing does not hold up the one who types. It has no password in it.
struct FormView
{
	struct FieldView
	{
		std::string label;
		std::string text; // empty for a password ...
		size_t dots = 0; // ... which has these
	};
	std::string title;
	std::vector<FieldView> fields;
	size_t current = 0;
	std::string message;
	bool isProblem = false;
	bool isLastField = false;
	bool shift = false;
	bool signs = false;
	int row = 0;
	int column = 0;
};

class SignInForm
{
  public:
	void Open(SignInFormKind newKind);
	void Typed(int key, std::string_view text); // on the thread of the game's window
	bool IsOpen();

  private:
	void Run();
	void Show(const Picture &picture, uint32_t shown);
	void Close(); // from here on all with the lock held
	void Press(uint16_t buttons);
	void PressKey();
	void Move(uint16_t direction);
	void AddCharacter(char character);
	void DeleteCharacter();
	void GoToField(size_t field);
	void NextOrSend();
	void Send();
	void Say(const std::string &text, bool problem);
	FormView View() const;

	std::mutex lock;
	bool isOpen = false;
	bool hasThread = false; // the one of the last window may still be on its way out
	SignInFormKind kind = SignInFormKind::SignIn;
	std::vector<Field> fields;
	size_t current = 0;
	std::string message;
	bool isProblem = false;
	bool isWaiting = false; // for the server
	uint32_t attempt = 0; // an answer to an earlier one is no longer of interest
	bool shift = false;
	bool signs = false;
	int row = 1;
	int column = 0;
	bool hasChanged = false;
};

// The one window. Never freed: the account's thread may still have an answer for it when the process ends.
SignInForm &
Form()
{
	static SignInForm *const form = new SignInForm;
	return *form;
}

const char *
TitleOf(const SignInFormKind kind)
{
	switch (kind)
	{
		case SignInFormKind::SignUp:
			return "CREATE ACCOUNT";
		case SignInFormKind::ChangePassword:
			return "CHANGE PASSWORD";
		case SignInFormKind::AddFriend:
			return "ADD FRIEND";
		default:
			return "SIGN IN";
	}
}

void
SignInForm::Open(const SignInFormKind newKind)
{
	const std::lock_guard<std::mutex> hold(lock);
	if (isOpen)
	{
		return;
	}
	kind = newKind;
	fields.clear();
	switch (kind)
	{
		case SignInFormKind::SignIn:
			fields = {{"NAME", false, {}}, {"PASSWORD", true, {}}};
			message = "";
			break;
		case SignInFormKind::SignUp:
			fields = {{"NAME", false, {}}, {"PASSWORD", true, {}}, {"PASSWORD AGAIN", true, {}}};
			message = "Other players see the name. Nobody can get a lost password back, so write it down.";
			break;
		case SignInFormKind::ChangePassword:
			fields = {{"OLD PASSWORD", true, {}}, {"NEW PASSWORD", true, {}}, {"NEW PASSWORD AGAIN", true, {}}};
			message = "Every other PC has to sign in again afterwards.";
			break;
		case SignInFormKind::AddFriend:
			fields = {{"NAME", false, {}}};
			message = "The name of the other player's account. They get a request, and have to say yes.";
			break;
	}
	current = 0;
	isProblem = false;
	isWaiting = false;
	attempt++;
	shift = false;
	signs = false;
	row = 1;
	column = 0;
	isOpen = true;
	hasChanged = true;
	cellPad_set_dialog(1);
	rsx_vulkan_backend_set_typing([](const int key, const char *const text)
		{ Form().Typed(key, text); });
	if (!hasThread)
	{
		hasThread = true;
		std::thread(&SignInForm::Run, this).detach();
	}
}

bool
SignInForm::IsOpen()
{
	const std::lock_guard<std::mutex> hold(lock);
	return isOpen;
}

void
SignInForm::Close()
{
	isOpen = false;
	fields.clear(); // wipes the passwords
	rsx_vulkan_backend_set_typing(nullptr);
	cellPad_set_dialog(0);
	rsx_vulkan_backend_hide_panel();
}

void
SignInForm::Say(const std::string &text, const bool problem)
{
	message = text;
	isProblem = problem;
	hasChanged = true;
}

void
SignInForm::AddCharacter(const char character)
{
	if (character < ' ' || character > '~')
	{
		Say("Only plain letters, digits and signs, please: every keyboard has those.", true);
		return;
	}
	constexpr size_t NameSize = 16;
	Field &field = fields[current];
	if (!field.isSecret && field.text.Text().size() >= NameSize)
	{
		return;
	}
	field.text.Add(character);
	hasChanged = true;
}

void
SignInForm::DeleteCharacter()
{
	fields[current].text.RemoveLast();
	hasChanged = true;
}

void
SignInForm::GoToField(const size_t field)
{
	current = std::min(field, fields.size() - 1);
	hasChanged = true;
}

void
SignInForm::NextOrSend()
{
	if (current + 1 < fields.size())
	{
		GoToField(current + 1);
		return;
	}
	Send();
}

// Checks what can be checked here and asks the server for the rest.
void
SignInForm::Send()
{
	const auto emptyField = std::find_if(fields.begin(), fields.end(), [](const Field &field)
		{ return field.text.Text().empty(); });
	if (emptyField != fields.end())
	{
		GoToField(static_cast<size_t>(emptyField - fields.begin()));
		Say("This field is still empty.", true);
		return;
	}
	const bool isTypedTwice = kind == SignInFormKind::SignUp || kind == SignInFormKind::ChangePassword;
	if (isTypedTwice && fields[1].text.Text() != fields[2].text.Text())
	{
		fields[2].text.Clear();
		GoToField(2);
		Say("The two passwords are not the same. Type the second one again.", true);
		return;
	}
	isWaiting = true;
	Say("Asking the server ...", false);
	attempt++;
	OnlineResult result = [this, asked = attempt](const std::string &problem, const bool isWrongPassword)
	{
		const std::lock_guard<std::mutex> hold(lock);
		if (!isOpen || asked != attempt)
		{
			return;
		}
		isWaiting = false;
		if (problem.empty())
		{
			Close();
			return;
		}
		if (isWrongPassword)
		{
			const size_t wrongField = kind == SignInFormKind::ChangePassword ? 0 : 1;
			fields[wrongField].text.Clear();
			GoToField(wrongField);
		}
		Say(isWrongPassword && kind == SignInFormKind::ChangePassword ? "The old password is wrong." : problem, true);
	};
	if (kind == SignInFormKind::ChangePassword)
	{
		OnlineAccount_ChangePassword(fields[0].text, fields[1].text, std::move(result));
		return;
	}
	const std::string name(fields[0].text.Text());
	if (kind == SignInFormKind::AddFriend)
	{
		OnlineFriends_Ask(name, std::move(result));
	}
	else if (kind == SignInFormKind::SignUp)
	{
		OnlineAccount_SignUp(name, fields[1].text, std::move(result));
	}
	else
	{
		OnlineAccount_SignIn(name, fields[1].text, std::move(result));
	}
}

void
SignInForm::Typed(const int key, const std::string_view text)
{
	const std::lock_guard<std::mutex> hold(lock);
	if (!isOpen)
	{
		return;
	}
	if (key == RSX_VULKAN_KEY_ESCAPE)
	{
		Close();
		return;
	}
	if (isWaiting)
	{
		return;
	}
	switch (key)
	{
		case RSX_VULKAN_KEY_TEXT:
			for (const char character : text.substr(0, text.find_first_of("\r\n"))) // a pasted line without its end
			{
				AddCharacter(character);
			}
			break;
		case RSX_VULKAN_KEY_BACKSPACE:
			DeleteCharacter();
			break;
		case RSX_VULKAN_KEY_TAB:
		case RSX_VULKAN_KEY_DOWN:
			GoToField((current + 1) % fields.size());
			break;
		case RSX_VULKAN_KEY_UP:
			GoToField((current + fields.size() - 1) % fields.size());
			break;
		case RSX_VULKAN_KEY_RETURN:
			NextOrSend();
			break;
		default:
			break;
	}
}

// Moves the mark on the keyboard, around its edges too. The row at the bottom has keys of two columns.
void
SignInForm::Move(const uint16_t direction)
{
	constexpr int Rows = KeyRows + 1;
	const int step = row == KeyRows ? KeyColumns / WideKeys : 1;
	if ((direction & CELL_PAD_CTRL_UP) != 0)
	{
		row = (row + Rows - 1) % Rows;
	}
	else if ((direction & CELL_PAD_CTRL_DOWN) != 0)
	{
		row = (row + 1) % Rows;
	}
	else if ((direction & CELL_PAD_CTRL_LEFT) != 0)
	{
		column = (column + KeyColumns - step) % KeyColumns;
	}
	else if ((direction & CELL_PAD_CTRL_RIGHT) != 0)
	{
		column = (column + step) % KeyColumns;
	}
	hasChanged = true;
}

// The character on a key of the page, with shift.
char
CharacterOf(const bool signs, const bool shift, const int row, const int column)
{
	const char character = (signs ? SignKeys : LetterKeys)[static_cast<size_t>(row)][static_cast<size_t>(column)];
	return shift && character >= 'a' && character <= 'z' ? static_cast<char>(character - 'a' + 'A') : character;
}

void
SignInForm::PressKey()
{
	if (row < KeyRows)
	{
		AddCharacter(CharacterOf(signs, shift, row, column));
		return;
	}
	switch (static_cast<WideKey>(column / (KeyColumns / WideKeys)))
	{
		case WideKey::Shift:
			shift = !shift;
			break;
		case WideKey::Signs:
			signs = !signs;
			break;
		case WideKey::Space:
			AddCharacter(' ');
			break;
		case WideKey::Delete:
			DeleteCharacter();
			break;
		case WideKey::Next:
			NextOrSend();
			break;
	}
	hasChanged = true;
}

// Buttons of the pad that went down, or that repeat.
void
SignInForm::Press(const uint16_t buttons)
{
	if ((buttons & CELL_PAD_CTRL_CIRCLE) != 0)
	{
		Close();
		return;
	}
	if (isWaiting)
	{
		return;
	}
	if ((buttons & Directions) != 0)
	{
		Move(buttons);
	}
	if ((buttons & CELL_PAD_CTRL_CROSS) != 0)
	{
		PressKey();
	}
	if ((buttons & CELL_PAD_CTRL_SQUARE) != 0)
	{
		DeleteCharacter();
	}
	if ((buttons & CELL_PAD_CTRL_TRIANGLE) != 0)
	{
		shift = !shift;
		hasChanged = true;
	}
	if ((buttons & CELL_PAD_CTRL_L1) != 0)
	{
		GoToField((current + fields.size() - 1) % fields.size());
	}
	if ((buttons & CELL_PAD_CTRL_R1) != 0)
	{
		GoToField((current + 1) % fields.size());
	}
	if ((buttons & CELL_PAD_CTRL_START) != 0 && !isWaiting)
	{
		Send();
	}
}

FormView
SignInForm::View() const
{
	FormView view;
	view.title = TitleOf(kind);
	for (const Field &field : fields)
	{
		const std::string_view text = field.text.Text();
		view.fields.push_back({field.label, field.isSecret ? std::string() : std::string(text), field.isSecret ? text.size() : 0});
	}
	view.current = current;
	view.message = message;
	view.isProblem = isProblem;
	view.isLastField = current + 1 == fields.size();
	view.shift = shift;
	view.signs = signs;
	view.row = row;
	view.column = column;
	return view;
}

// ---- the picture ----

// Cuts a text into lines at its spaces, none wider than the window.
std::vector<std::string>
CutMessage(const Font &font, const std::string &text)
{
	std::vector<std::string> lines;
	std::string line;
	for (size_t start = 0; start < text.size();)
	{
		const size_t end = std::min(text.find(' ', start), text.size());
		const std::string longer = line + (line.empty() ? "" : " ") + text.substr(start, end - start);
		if (!line.empty() && font.DrawLine(nullptr, longer, 0.0f, 0.0f, MessageSize, GreyColor) > InnerWidth)
		{
			lines.push_back(line);
			line = text.substr(start, end - start);
		}
		else
		{
			line = longer;
		}
		start = end + 1;
	}
	lines.push_back(line);
	return lines;
}

// Draws a key: its box, and its text in the middle.
void
DrawKey(Picture &picture, const Font &font, const std::string &text, const int left, const int top, const int across,
	const bool isMarked, const bool isOn)
{
	picture.FillRound(left, top, across, KeyHeight, 10.0f, isMarked ? MarkColor : BoxColor);
	const Color &color = isMarked ? MarkedTextColor : isOn ? MarkColor
														   : WhiteColor;
	const float size = text.size() > 1 ? LabelSize : KeySize;
	const float textWidth = font.DrawLine(nullptr, text, 0.0f, 0.0f, size, color);
	font.DrawLine(&picture, text, static_cast<float>(left) + (static_cast<float>(across) - textWidth) / 2.0f,
		static_cast<float>(top) + static_cast<float>(KeyHeight) / 2.0f + size * 0.33f, size, color);
}

void
DrawKeyboard(Picture &picture, const Font &font, const FormView &view, const int top)
{
	constexpr int Step = (InnerWidth + KeyGap) / KeyColumns;
	for (int row = 0; row < KeyRows; row++)
	{
		for (int column = 0; column < KeyColumns; column++)
		{
			DrawKey(picture, font, std::string(1, CharacterOf(view.signs, view.shift, row, column)), Margin + column * Step,
				top + row * (KeyHeight + KeyGap), Step - KeyGap, view.row == row && view.column == column, false);
		}
	}
	const std::array<std::string, WideKeys> names = {"SHIFT", view.signs ? "ABC" : "SIGNS", "SPACE", "DELETE", view.isLastField ? "DONE" : "NEXT"};
	constexpr int WideColumns = KeyColumns / WideKeys;
	for (int key = 0; key < WideKeys; key++)
	{
		DrawKey(picture, font, names[static_cast<size_t>(key)], Margin + key * WideColumns * Step, top + KeyRows * (KeyHeight + KeyGap),
			WideColumns * Step - KeyGap, view.row == KeyRows && view.column / WideColumns == key, key == 0 && view.shift);
	}
}

void
DrawField(Picture &picture, const Font &font, const FormView::FieldView &field, const int top, const bool isCurrent)
{
	const auto baseline = static_cast<float>(top + FieldBoxTop - 10);
	font.DrawLine(&picture, field.label, Margin, baseline, LabelSize, isCurrent ? MarkColor : GreyColor);
	const int boxTop = top + FieldBoxTop;
	constexpr int Border = 3;
	picture.FillRound(Margin, boxTop, InnerWidth, FieldBoxHeight, 12.0f, isCurrent ? MarkColor : BoxColor);
	picture.FillRound(Margin + Border, boxTop + Border, InnerWidth - 2 * Border, FieldBoxHeight - 2 * Border, 10.0f, BoxColor);

	constexpr int TextLeft = Margin + 20;
	constexpr int DotSize = 14;
	constexpr int DotStep = 21;
	constexpr size_t DotsMost = (InnerWidth - 60) / DotStep; // a longer password shows no more than these
	const size_t dots = std::min(field.dots, DotsMost);
	for (size_t dot = 0; dot < dots; dot++)
	{
		picture.FillRound(TextLeft + static_cast<int>(dot) * DotStep, boxTop + (FieldBoxHeight - DotSize) / 2, DotSize, DotSize,
			DotSize / 2.0f, WhiteColor);
	}
	const float textWidth = font.DrawLine(&picture, field.text, TextLeft, static_cast<float>(boxTop) + 46.0f, TextSize, WhiteColor);
	if (isCurrent)
	{
		// Where the next character goes.
		const int cursor = TextLeft + static_cast<int>(dots) * DotStep + static_cast<int>(textWidth) + 3;
		picture.FillRound(cursor, boxTop + 13, 4, FieldBoxHeight - 26, 1.0f, MarkColor);
	}
}

Picture
DrawForm(const Font &font, const FormView &view)
{
	const int messageTop = FieldsTop + static_cast<int>(view.fields.size()) * FieldStep;
	const int keysTop = messageTop + MessageHeight;
	constexpr int KeysHeight = (KeyRows + 1) * (KeyHeight + KeyGap);
	Picture picture(PanelWidth, keysTop + KeysHeight + HintHeight);
	picture.FillRound(0, 0, picture.Width(), picture.Height(), 24.0f, PanelColor);
	font.DrawLine(&picture, view.title, Margin, TitleBaseline, TitleSize, WhiteColor);
	for (size_t i = 0; i < view.fields.size(); i++)
	{
		DrawField(picture, font, view.fields[i], FieldsTop + static_cast<int>(i) * FieldStep, i == view.current);
	}
	float baseline = static_cast<float>(messageTop) + 30.0f;
	for (const std::string &line : CutMessage(font, view.message))
	{
		font.DrawLine(&picture, line, Margin, baseline, MessageSize, view.isProblem ? ProblemColor : GreyColor);
		baseline += 38.0f;
	}
	DrawKeyboard(picture, font, view, keysTop);
	const auto hintBaseline = static_cast<float>(keysTop + KeysHeight) + 32.0f;
	font.DrawLine(&picture, "X: press key    SQUARE: delete    TRIANGLE: shift    L1 / R1: other field", Margin, hintBaseline, HintSize, GreyColor);
	font.DrawLine(&picture, "START: send    CIRCLE: close    or use a keyboard", Margin, hintBaseline + 34.0f, HintSize, GreyColor);
	return picture;
}

// Puts a picture on the screen, unless the window that it shows is gone by now.
void
SignInForm::Show(const Picture &picture, const uint32_t shown)
{
	const std::lock_guard<std::mutex> hold(lock);
	if (isOpen && shown == attempt)
	{
		rsx_vulkan_backend_show_panel(picture.Bytes(), static_cast<uint32_t>(picture.Width()), static_cast<uint32_t>(picture.Height()));
	}
}

// The window's thread: reads the pad and draws, until the window is closed.
void
SignInForm::Run()
{
	const Font font;
	uint16_t repeating = 0;
	Clock::time_point repeatAt;
	std::unique_lock<std::mutex> hold(lock);
	while (isOpen)
	{
		const uint16_t pressed = cellPad_dialog_pressed();
		const uint16_t held = cellPad_dialog_held() & (Directions | CELL_PAD_CTRL_SQUARE);
		const Clock::time_point now = Clock::now();
		if (held != repeating)
		{
			repeating = held;
			repeatAt = now + RepeatStart;
		}
		uint16_t buttons = pressed;
		if (repeating != 0 && now >= repeatAt)
		{
			buttons |= repeating;
			repeatAt = now + RepeatStep;
		}
		if (buttons != 0)
		{
			Press(buttons);
		}
		const bool draws = isOpen && hasChanged;
		const uint32_t shown = attempt;
		const FormView view = draws ? View() : FormView();
		hasChanged = false;
		hold.unlock();
		if (draws)
		{
			Show(DrawForm(font, view), shown); // the drawing takes its time, nobody waits for it
		}
		std::this_thread::sleep_for(Tick);
		hold.lock();
	}
	hasThread = false;
}

} // namespace

void
SignInForm_Open(const SignInFormKind kind)
{
	Form().Open(kind);
}

bool
SignInForm_IsOpen()
{
	return Form().IsOpen();
}
