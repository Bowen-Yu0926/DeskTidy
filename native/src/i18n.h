#pragma once

#include <string>

// UI language: "zh" (default) or "en".
// Persisted at %LocalAppData%\DeskTidyNative\ui_lang.txt

void LoadLanguage();
const char* CurrentLang();
void SetLanguage(const char* lang);
void ToggleLanguage();

// Lookup builtin zh/en string table. Missing en entry → zh fallback
// (never blank); key absent from both tables → widened key bytes.
std::wstring Tr(const char* key);

// Tr + {0}/{1}/{2} placeholder substitution (whole-sentence templates,
// never split a sentence around a dynamic value).
std::wstring TrFmt(const char* key, const std::wstring& a);
std::wstring TrFmt(const char* key, const std::wstring& a,
                   const std::wstring& b);
std::wstring TrFmt(const char* key, const std::wstring& a,
                   const std::wstring& b, const std::wstring& c);
