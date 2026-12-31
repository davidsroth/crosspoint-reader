#pragma once

#include <string>

// Done with: marked finished in the Library, or read to the end. Home and the lock screen pass
// these over for the next most recently opened.
namespace finished {

// Marks by hand: server ids, and paths for whatever is on the card.
inline constexpr char MARKS_FILE[] = "/.crosspoint/finished.json";

bool isDone(const std::string& path);

}  // namespace finished
