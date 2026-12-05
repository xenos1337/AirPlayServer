#include "FgUtf8Utils.h"
#include <Windows.h>
#include <string.h>
#include "AirPlayCore.h"

CFgUtf8Utils::CFgUtf8Utils()
{
}


CFgUtf8Utils::~CFgUtf8Utils()
{
}

std::string CFgUtf8Utils::UTF16_To_UTF8(const wchar_t* utf16Text)
{
	if (utf16Text == NULL)
		return std::string();
	int len = ::WideCharToMultiByte(CP_UTF8, 0, utf16Text, -1, NULL, 0, NULL, NULL);
	if (len <= 1)
		return std::string();
	std::string dest((size_t)len, '\0');
	::WideCharToMultiByte(CP_UTF8, 0, utf16Text, -1, &dest[0], len, NULL, NULL);
	dest.resize((size_t)len - 1);

	return dest;
}

static bool IsChineseCodePoint(unsigned int codePoint)
{
	return (codePoint >= 0x3400 && codePoint <= 0x4DBF) ||
		(codePoint >= 0x4E00 && codePoint <= 0x9FFF) ||
		(codePoint >= 0xF900 && codePoint <= 0xFAFF) ||
		(codePoint >= 0x20000 && codePoint <= 0x2FA1F) ||
		(codePoint >= 0x30000 && codePoint <= 0x323AF);
}

static bool IsControlCodePoint(unsigned int codePoint)
{
	return codePoint < 0x20 || (codePoint >= 0x7F && codePoint <= 0x9F);
}

// The Unicode White_Space characters that are not control characters.
static bool IsSpaceCodePoint(unsigned int codePoint)
{
	return codePoint == 0x20 || codePoint == 0xA0 || codePoint == 0x1680 ||
		(codePoint >= 0x2000 && codePoint <= 0x200A) ||
		codePoint == 0x2028 || codePoint == 0x2029 || codePoint == 0x202F ||
		codePoint == 0x205F || codePoint == 0x3000;
}

bool CFgUtf8Utils::IsReceiverNameValid(const char* name)
{
	if (name == NULL) {
		return false;
	}
	size_t byteLength = strnlen(name, AP_NAME_MAX_BYTES + 1);
	if (byteLength == 0 || byteLength > AP_NAME_MAX_BYTES) {
		return false;
	}

	// UTF-16 never needs more units than UTF-8 needs bytes.
	wchar_t wideName[AP_NAME_MAX_BYTES];
	int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
		name, (int)byteLength, wideName, AP_NAME_MAX_BYTES);
	if (length <= 0) {
		return false;
	}

	bool blank = true;
	for (int i = 0; i < length; ++i) {
		unsigned int codePoint = wideName[i];
		if (codePoint >= 0xD800 && codePoint <= 0xDBFF) {
			if (i + 1 >= length ||
				wideName[i + 1] < 0xDC00 || wideName[i + 1] > 0xDFFF) {
				return false;
			}
			codePoint = 0x10000 + ((codePoint - 0xD800) << 10) +
				(wideName[++i] - 0xDC00);
		} else if (codePoint >= 0xDC00 && codePoint <= 0xDFFF) {
			return false;
		}
		if (IsControlCodePoint(codePoint) || IsChineseCodePoint(codePoint)) {
			return false;
		}
		if (!IsSpaceCodePoint(codePoint)) {
			blank = false;
		}
	}
	return !blank;
}
