#pragma once

#include <string>

// Random toast line for a pet action (pet/wake/wait/fall/trash;
// sleep only for xianjian, whose wait is a nap leaning on a tree).
// character: "hoodie", "voyage", or empty → hoodie defaults.
std::wstring PetActionLine(const std::wstring& character,
                           const char* action);
