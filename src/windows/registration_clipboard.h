#pragma once
#include <string>

namespace nskkzime::windows {
// A null error indicates that the text was read (it may be empty).
const wchar_t* read_registration_clipboard(std::wstring& text);
}
