#pragma once
#include <string>

class CFgUtf8Utils
{
public:
	CFgUtf8Utils();
	~CFgUtf8Utils();

	static std::string UTF16_To_UTF8(const wchar_t* utf16Text);
	// True for a name that can be advertised as it is: valid UTF-8, not empty
	// or blank, at most AP_NAME_MAX_BYTES bytes, no control characters and no
	// Chinese characters.
	static bool IsReceiverNameValid(const char* name);
};

