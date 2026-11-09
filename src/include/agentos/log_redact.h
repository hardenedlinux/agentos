#pragma once
// Helpers for keeping user content (goals, prompts, LLM output, task_json)
// out of the daemon log. The daemon log is operational: at info level it
// records ids and sizes, never the text a user typed or an LLM produced.
// Full payloads are logged only at trace, which no production config sets.

#include <cstddef>
#include <string>
#include <string_view>

namespace agentos
{
  // "<first n bytes>…(N bytes)" — for error paths where a short excerpt
  // helps diagnose a malformed LLM response. Cuts on a UTF-8 boundary.
  inline std::string log_preview (std::string_view s, std::size_t n = 200)
  {
    if (s.size () <= n)
      return std::string (s);
    std::size_t cut = n;
    while (cut > 0
           && (static_cast<unsigned char> (s[cut]) & 0xC0) == 0x80)
      --cut;
    return std::string (s.substr (0, cut)) + "…(" + std::to_string (s.size ())
           + " bytes)";
  }
} // namespace agentos
