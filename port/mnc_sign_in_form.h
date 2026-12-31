// mnc: online play, the window for signing in, for making an account and for the name of a new friend. How it works is written out in
// mnc_sign_in_form.cpp. Any thread.

#ifndef MNC_SIGN_IN_FORM_H
#define MNC_SIGN_IN_FORM_H

enum class SignInFormKind
{
	SignIn,
	SignUp,
	ChangePassword,
	AddFriend
};

// Shows the window over the game, empty. Does nothing while it is there already.
void SignInForm_Open(SignInFormKind kind);
bool SignInForm_IsOpen();

#endif // MNC_SIGN_IN_FORM_H
