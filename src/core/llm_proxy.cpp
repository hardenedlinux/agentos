/**
 * agentos/llm/llm_proxy.cpp
 *
 * ADR-012: LLM calls are synchronous, non-streaming.
 * ADR-017: Single LlmProxy instance; all LLM traffic flows through it.
 *
 * HTTP transport: cpp-httplib with OpenSSL support.
 * Provider selection: derived from base_url (anthropic.com → Anthropic API;
 *                     everything else → OpenAI-compatible).
 */
#include "agentos/llm_proxy.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <functional>
#include <random>
#include <string>
#include <thread>

#include <httplib.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <rapidjson/document.h>
#include <rapidjson/error/en.h>
#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>
#include <spdlog/spdlog.h>

namespace agentos
{

  // ─────────────────────────────────────────────────────────────────────────────
  // Internal helpers
  // ─────────────────────────────────────────────────────────────────────────────

  // ADR-040: DeepSeek accepts user_id matching [A-Za-z0-9_-]{1,512}; any
  // other value is rejected with HTTP 400. "0" (the default user) is valid
  // as-is. An AgentOS id outside that alphabet (e.g. an email) is mapped to
  // a stable, opaque "sha256_<hex>" so each tenant keeps its own
  // provider-side identity without leaking the raw id (DeepSeek asks that
  // user_id carry no private information).
  std::string deepseek_user_id (const std::string &uid)
  {
    const bool valid
      = !uid.empty () && uid.size () <= 512
        && std::all_of (uid.begin (), uid.end (),
                        [] (unsigned char c)
                        { return std::isalnum (c) || c == '-' || c == '_'; });
    if (valid)
      return uid;

    unsigned char md[EVP_MAX_MD_SIZE];
    unsigned int md_len = 0;
    EVP_Digest (uid.data (), uid.size (), md, &md_len, EVP_sha256 (), nullptr);
    static constexpr char hex[] = "0123456789abcdef";
    std::string out = "sha256_";
    for (unsigned int i = 0; i < md_len; ++i)
      {
        out += hex[md[i] >> 4];
        out += hex[md[i] & 0xf];
      }
    return out;
  }

  namespace
  {

    // Trim leading/trailing ASCII whitespace (incl. CR/LF). Keys and URLs
    // read from files / `echo`ed into env vars commonly carry a trailing
    // newline; left in place it makes httplib reject the request with
    // Error::InvalidHeaders ("Invalid headers") before anything is sent.
    std::string trim_ws (const std::string &s)
    {
      const char *ws = " \t\r\n\v\f";
      const auto b = s.find_first_not_of (ws);
      if (b == std::string::npos)
        return "";
      const auto e = s.find_last_not_of (ws);
      return s.substr (b, e - b + 1);
    }

    // RFC 9110 field-value characters as httplib checks them (visible ASCII
    // or obs-text; interior SP/HTAB allowed). Returns the offending index,
    // or npos if the value is acceptable.
    size_t bad_header_char (const std::string &v)
    {
      for (size_t i = 0; i < v.size (); ++i)
        {
          const unsigned char c = static_cast<unsigned char> (v[i]);
          const bool vchar = (c >= 33 && c <= 126) || c >= 128;
          const bool inner_ws
            = (c == ' ' || c == '\t') && i > 0 && i + 1 < v.size ();
          if (!vchar && !inner_ws)
            return i;
        }
      return std::string::npos;
    }

    // Strip scheme prefix so httplib::SSLClient receives only the host.
    std::string strip_scheme (const std::string &url)
    {
      if (url.size () > 8 && url.substr (0, 8) == "https://")
        return url.substr (8);
      if (url.size () > 7 && url.substr (0, 7) == "http://")
        return url.substr (7);
      return url;
    }

    // ADR-017 (DeepSeek-specific 429 handling).
    //
    // DeepSeek's 429 is a concurrency-slot rejection (per-account /
    // per-user_id concurrent-connection ceiling), not a fixed-window
    // token/request quota -- a slot frees the instant some other in-flight
    // request on the account completes. That makes the wait typically
    // short and self-clearing, so it is worth retrying the same request in
    // place rather than immediately failing the step and letting ADR-031's
    // max_step_retries re-invoke the whole Adviser from scratch.
    //
    // Bounded by elapsed wall time (`max_wait_s`), not attempt count -- an
    // attempt-count budget has no natural relationship to "keep waiting
    // while the account is at its concurrency ceiling right now". This is
    // deliberately separate from the generic network/5xx retry loop in
    // perform_call, which stays attempt-counted (kMaxAttempts).
    //
    // This scoped to DeepSeek `base_url`s only -- other OpenAI-compatible
    // providers' 429s continue to fall under the ordinary "4xx: no retry"
    // rule until a provider's own documented semantics justify the same
    // treatment. Detection is by HTTP status code only, never by parsing
    // the response body: DeepSeek (like other providers) may return error
    // detail as a nested object ({"error": {"message": "..."}}) rather
    // than a string, and status-code detection sidesteps that entirely.
    //
    // Retries synchronously inside the pool thread that drew the request --
    // consistent with LlmProxy's existing blocking model -- rather than
    // requeuing the item to the back of the shared queue. Accepted
    // trade-off: Suite jobs are already split into discrete steps
    // (ADR-031), so one stalled invocation only holds one thread for one
    // step of one job, not the rest of that job's pipeline or other jobs.
    httplib::Result retry_deepseek_429 (
      const std::function<httplib::Result ()> &send, int max_wait_s)
    {
      const auto deadline = std::chrono::steady_clock::now ()
                           + std::chrono::seconds (max_wait_s);
      int backoff_s = 2;
      httplib::Result res;

      std::random_device rd;
      std::mt19937 gen (rd ());
      std::uniform_int_distribution<int> jitter_ms (0, 1000);

      while (std::chrono::steady_clock::now () < deadline)
      {
        spdlog::warn (
          "[llm_proxy] DeepSeek 429 (concurrency limit); retrying in {}s",
          backoff_s);
        std::this_thread::sleep_for (std::chrono::seconds (backoff_s)
                                     + std::chrono::milliseconds (
                                         jitter_ms (gen)));
        backoff_s = std::min (backoff_s * 2, 30);

        res = send ();
        if (res && res->status != 429)
          return res; // success, or a different error -- let the caller
                       // fall back into its normal status handling

        // still 429, or a network hiccup mid-backoff: keep retrying
        // against the same deadline
      }

      spdlog::error (
        "[llm_proxy] DeepSeek 429: rate_limit_max_wait_s ({}) exceeded",
        max_wait_s);
      return res; // last result (429, or empty on network failure)
    }

  } // namespace

  // Serialise an Anthropic-format request body.
  std::string build_anthropic_body (const LlmRequest &req)
    {
      rapidjson::Document doc;
      doc.SetObject ();
      auto &alloc = doc.GetAllocator ();

      doc.AddMember (
        "model",
        rapidjson::Value (req.model.c_str (),
                          static_cast<rapidjson::SizeType> (req.model.size ()),
                          alloc),
        alloc);
      doc.AddMember ("max_tokens", req.max_tokens, alloc);

      if (!req.system_prompt.empty ())
        doc.AddMember ("system",
                       rapidjson::Value (req.system_prompt.c_str (),
                                         static_cast<rapidjson::SizeType> (
                                           req.system_prompt.size ()),
                                         alloc),
                       alloc);

      rapidjson::Value msgs (rapidjson::kArrayType);
      {
        rapidjson::Value msg (rapidjson::kObjectType);
        msg.AddMember ("role", rapidjson::Value ("user", 4, alloc), alloc);
        rapidjson::Value text (
          req.user_prompt.c_str (),
          static_cast<rapidjson::SizeType> (req.user_prompt.size ()), alloc);
        if (!req.image)
          msg.AddMember ("content", text, alloc);
        else
        {
          // ADR-017 "Image input": [image block, text block].
          rapidjson::Value source (rapidjson::kObjectType);
          source.AddMember ("type", rapidjson::Value ("base64", 6, alloc),
                            alloc);
          source.AddMember (
            "media_type",
            rapidjson::Value (req.image->media_type.c_str (),
                              static_cast<rapidjson::SizeType> (
                                req.image->media_type.size ()),
                              alloc),
            alloc);
          source.AddMember (
            "data",
            rapidjson::Value (req.image->base64.c_str (),
                              static_cast<rapidjson::SizeType> (
                                req.image->base64.size ()),
                              alloc),
            alloc);
          rapidjson::Value image_block (rapidjson::kObjectType);
          image_block.AddMember ("type", rapidjson::Value ("image", 5, alloc),
                                 alloc);
          image_block.AddMember ("source", source, alloc);
          rapidjson::Value text_block (rapidjson::kObjectType);
          text_block.AddMember ("type", rapidjson::Value ("text", 4, alloc),
                                alloc);
          text_block.AddMember ("text", text, alloc);
          rapidjson::Value content (rapidjson::kArrayType);
          content.PushBack (image_block, alloc);
          content.PushBack (text_block, alloc);
          msg.AddMember ("content", content, alloc);
        }
        msgs.PushBack (msg, alloc);
      }
      doc.AddMember ("messages", msgs, alloc);

      rapidjson::StringBuffer buf;
      rapidjson::Writer<rapidjson::StringBuffer> w (buf);
      doc.Accept (w);
      return buf.GetString ();
    }

    // Serialise an OpenAI-compatible request body.
    std::string build_openai_body (const LlmRequest &req, bool is_deepseek)
    {
      rapidjson::Document doc;
      doc.SetObject ();
      auto &alloc = doc.GetAllocator ();

      doc.AddMember (
        "model",
        rapidjson::Value (req.model.c_str (),
                          static_cast<rapidjson::SizeType> (req.model.size ()),
                          alloc),
        alloc);

      rapidjson::Value messages (rapidjson::kArrayType);

      if (!req.system_prompt.empty ())
      {
        rapidjson::Value sys (rapidjson::kObjectType);
        sys.AddMember ("role", rapidjson::Value ("system", 6, alloc), alloc);
        sys.AddMember ("content",
                       rapidjson::Value (req.system_prompt.c_str (),
                                         static_cast<rapidjson::SizeType> (
                                           req.system_prompt.size ()),
                                         alloc),
                       alloc);
        messages.PushBack (sys, alloc);
      }

      {
        rapidjson::Value user (rapidjson::kObjectType);
        user.AddMember ("role", rapidjson::Value ("user", 4, alloc), alloc);
        rapidjson::Value text (
          req.user_prompt.c_str (),
          static_cast<rapidjson::SizeType> (req.user_prompt.size ()), alloc);
        if (!req.image)
          user.AddMember ("content", text, alloc);
        else
        {
          // ADR-017 "Image input": [text part, image_url part] with an
          // inline data: URL. Images are allowed in the user message only.
          const std::string url = "data:" + req.image->media_type + ";base64,"
                                  + req.image->base64;
          rapidjson::Value text_part (rapidjson::kObjectType);
          text_part.AddMember ("type", rapidjson::Value ("text", 4, alloc),
                               alloc);
          text_part.AddMember ("text", text, alloc);
          rapidjson::Value image_url (rapidjson::kObjectType);
          image_url.AddMember (
            "url",
            rapidjson::Value (url.c_str (),
                              static_cast<rapidjson::SizeType> (url.size ()),
                              alloc),
            alloc);
          rapidjson::Value image_part (rapidjson::kObjectType);
          image_part.AddMember ("type",
                                rapidjson::Value ("image_url", 9, alloc), alloc);
          image_part.AddMember ("image_url", image_url, alloc);
          rapidjson::Value content (rapidjson::kArrayType);
          content.PushBack (text_part, alloc);
          content.PushBack (image_part, alloc);
          user.AddMember ("content", content, alloc);
        }
        messages.PushBack (user, alloc);
      }

      doc.AddMember ("messages", messages, alloc);
      doc.AddMember ("max_tokens", req.max_tokens, alloc);

      // DeepSeek uses user_id as its provider-side multi-tenant isolation key.
      // Never send this field to unrelated OpenAI-compatible providers: the
      // AgentOS tenant identity is internal, while user_id has provider-
      // specific semantics.
      if (is_deepseek && !req.user_id.empty ())
        {
          const std::string uid = deepseek_user_id (req.user_id);
          doc.AddMember (
            "user_id",
            rapidjson::Value (uid.c_str (),
                              static_cast<rapidjson::SizeType> (uid.size ()),
                              alloc),
            alloc);
        }

      // Disable DeepSeek chain-of-thought reasoning by default (ADR future).
      // Reasoning adds significant latency and token cost with no benefit for
      // structured JSON outputs. Will be made configurable per-Adviser later.
      // Both fields for compatibility across DeepSeek API versions.
      rapidjson::Value thinking (rapidjson::kObjectType);
      thinking.AddMember ("type",
                          rapidjson::Value ("disabled", alloc).Move (),
                          alloc);
      doc.AddMember ("thinking", thinking.Move (), alloc);
      doc.AddMember ("enable_thinking", false, alloc);

      rapidjson::StringBuffer buf;
      rapidjson::Writer<rapidjson::StringBuffer> w (buf);
      doc.Accept (w);
      return buf.GetString ();
    }

  namespace
  {
    // Extract content string from a parsed Anthropic response.
    Result<std::string> extract_anthropic_content (const rapidjson::Document &d)
    {
      if (!d.HasMember ("content") || !d["content"].IsArray ()
          || d["content"].Size () == 0)
        return Result<std::string> (
          Error{"Anthropic response missing 'content' array"}, ErrorTag{});

      const auto &block = d["content"][0];
      if (!block.HasMember ("text") || !block["text"].IsString ())
        return Result<std::string> (
          Error{"Anthropic response block missing 'text'"}, ErrorTag{});

      return Result<std::string> (std::string (block["text"].GetString ()));
    }

    // Extract content string from a parsed OpenAI-compatible response.
    Result<std::string> extract_openai_content (const rapidjson::Document &d)
    {
      if (!d.HasMember ("choices") || !d["choices"].IsArray ()
          || d["choices"].Size () == 0)
        return Result<std::string> (
          Error{"LLM response missing 'choices' array"}, ErrorTag{});

      const auto &choice = d["choices"][0];
      if (!choice.HasMember ("message")
          || !choice["message"].HasMember ("content"))
        return Result<std::string> (
          Error{"LLM response missing 'message.content'"}, ErrorTag{});

      const auto &c = choice["message"]["content"];
      if (!c.IsString ())
        return Result<std::string> (
          Error{"LLM message.content is not a string"}, ErrorTag{});

      return Result<std::string> (std::string (c.GetString ()));
    }

    // Parse token usage from OpenAI-compatible response (best-effort).
    void extract_openai_usage (const rapidjson::Document &d,
                               int &prompt_tokens, int &completion_tokens)
    {
      prompt_tokens = 0;
      completion_tokens = 0;
      if (!d.HasMember ("usage") || !d["usage"].IsObject ())
        return;
      const auto &u = d["usage"];
      if (u.HasMember ("prompt_tokens") && u["prompt_tokens"].IsInt ())
        prompt_tokens = u["prompt_tokens"].GetInt ();
      if (u.HasMember ("completion_tokens") && u["completion_tokens"].IsInt ())
        completion_tokens = u["completion_tokens"].GetInt ();
    }

  } // namespace

  // ─────────────────────────────────────────────────────────────────────────────
  // perform_call — one HTTP round-trip, called from worker_loop
  // ─────────────────────────────────────────────────────────────────────────────

  Result<LlmResponse> LlmProxy::perform_call (const LlmRequest &req,
                                              int timeout_s,
                                              int rate_limit_max_wait_s)
  {
    // Sanitize/validate the values that end up in HTTP headers (Host,
    // Authorization / x-api-key) up front. A bad value is a configuration
    // error: fail once with a precise message instead of surfacing
    // httplib's opaque "Invalid headers" as a retried network error.
    const std::string api_key = trim_ws (req.api_key);
    const std::string base_url = trim_ws (req.base_url);
    if (api_key.size () != req.api_key.size ())
      spdlog::warn ("[llm_proxy] API key had leading/trailing whitespace "
                    "(e.g. a trailing newline) — trimmed");
    if (api_key.empty ())
      return Result<LlmResponse> (
        Error{"LLM API key is empty — set AGENTOS_LLM_API_KEY (Master / "
              "daemon default) or AGENTOS_ADVISER_API_KEY (Advisers, Forge)"},
        ErrorTag{});
    if (const auto i = bad_header_char (api_key); i != std::string::npos)
      return Result<LlmResponse> (
        Error{"LLM API key contains an invalid character (byte 0x"
              + [] (unsigned char c) {
                  static constexpr char hx[] = "0123456789abcdef";
                  return std::string{hx[c >> 4], hx[c & 0xf]};
                } (static_cast<unsigned char> (api_key[i]))
              + " at position " + std::to_string (i)
              + ") — check the key's env var / file for stray control "
                "characters or embedded whitespace"},
        ErrorTag{});

    const bool is_anthropic
      = base_url.find ("anthropic.com") != std::string::npos;
    // ADR-017 (DeepSeek-specific 429 handling) -- see retry_deepseek_429
    // above for why this provider gets a carve-out from the generic
    // "4xx: no retry" rule.
    const bool is_deepseek
      = base_url.find ("deepseek.com") != std::string::npos;

    std::string host = strip_scheme (base_url);
    while (!host.empty () && host.back () == '/')
      host.pop_back ();
    if (host.empty () || bad_header_char (host) != std::string::npos
        || host.find ('/') != std::string::npos)
      return Result<LlmResponse> (
        Error{"LLM base_url is invalid: '" + base_url
              + "' — expected scheme + host only, e.g. "
                "https://api.deepseek.com"},
        ErrorTag{});
    const std::string path = is_anthropic ? "/v1/messages" : req.api_path;
    const std::string body
      = is_anthropic ? build_anthropic_body (req)
                     : build_openai_body (req, is_deepseek);

    // Content-Type is NOT set here: cli.Post's content_type argument adds
    // it, and httplib's Headers is a multimap, so setting it in both places
    // sends the header twice. Servers merge duplicates into
    // "application/json, application/json" and strict ones (DeepSeek)
    // reject the request with 415.
    httplib::Headers headers;
    if (is_anthropic)
      headers = {{"x-api-key", api_key},
                 {"anthropic-version", "2023-06-01"}};
    else
      headers = {{"Authorization", "Bearer " + api_key}};

    // CA bundle: AGENTOS_CA_CERT_PATH env var → system default
    const char *ca_env = std::getenv ("AGENTOS_CA_CERT_PATH");
    const std::string ca_path
      = (ca_env && *ca_env) ? ca_env : "/etc/ssl/certs/ca-certificates.crt";

    // host must outlive this lambda; it is a local std::string in scope
    // for the remainder of the function. Constructs a fresh SSLClient per
    // call, matching the previous per-attempt construction -- shared now
    // by both the outer attempt loop and retry_deepseek_429's inner loop.
    constexpr int kConnectTimeoutS = 15;
    auto send_once = [&] () -> httplib::Result {
      httplib::SSLClient cli (host, 443);
      cli.set_ca_cert_path (ca_path);
      // Connect and read are bounded separately: timeout_s is sized for
      // how long the provider may take to generate a long completion
      // (default 3600s), which is far too long to wait on a host that is
      // simply unreachable. A failed connect is retried (never reached
      // the provider); a read timeout is not (see perform_call).
      cli.set_connection_timeout (kConnectTimeoutS, 0);
      cli.set_read_timeout (timeout_s, 0);
      return cli.Post (path, headers, body, "application/json");
    };

    constexpr int kMaxAttempts = 3;

    // ADR-040: every job-originated call must carry the owning user_id.
    // "0" is the default registered user and is logged/sent verbatim; only
    // a genuinely empty id is a missing call-site propagation (a defect).
    if (req.user_id.empty ())
      spdlog::warn ("[llm_proxy] request to {}{} has no user_id — an LLM "
                    "call site is not propagating the job owner (ADR-040)",
                    host, path);

    for (int attempt = 0; attempt < kMaxAttempts; ++attempt)
      {
        spdlog::info ("[llm_proxy] attempt {}/{} → {}{} user_id='{}'",
                      attempt + 1, kMaxAttempts, host, path, req.user_id);

        auto res = send_once ();

        // ADR-017 (DeepSeek-specific 429 handling): intercept before the
        // generic 4xx branch below. Does not consume this iteration's
        // slot in kMaxAttempts -- see retry_deepseek_429's own bound.
        if (res && res->status == 429 && is_deepseek)
          res = retry_deepseek_429 (send_once, rate_limit_max_wait_s);

        if (!res)
      {
        const std::string err = httplib::to_string (res.error ());
        spdlog::warn ("[llm_proxy] network error: {}", err);
        // Request-construction errors are deterministic — retrying the
        // identical request cannot succeed.
        if (res.error () == httplib::Error::InvalidHeaders)
          return Result<LlmResponse> (
            Error{"Invalid request headers (check model/base_url/api_key "
                  "configuration): " + err},
            ErrorTag{});
        // Only retry when the request provably never reached the provider
        // (connect/TLS-handshake phase, or the body was not fully sent).
        // A read timeout or a connection dropped mid-response means the
        // provider already accepted the request and keeps generating --
        // and billing -- whether or not we are still listening; resending
        // it pays for the same completion again. Slow long completions
        // hitting timeout_s were retried exactly this way, three times.
        const auto e = res.error ();
        const bool never_reached
          = e == httplib::Error::Connection
            || e == httplib::Error::ConnectionTimeout
            || e == httplib::Error::SSLConnection
            || e == httplib::Error::ProxyConnection
            || e == httplib::Error::BindIPAddress
            || e == httplib::Error::Write;
        if (!never_reached)
          return Result<LlmResponse> (
            Error{"Network error after the request was sent (not retried, "
                  "the provider may have billed it; raise [llm] timeout_s "
                  "if this is a timeout): " + err},
            ErrorTag{});
        if (attempt < kMaxAttempts - 1)
        {
          std::this_thread::sleep_for (std::chrono::milliseconds (500));
          continue;
        }
        return Result<LlmResponse> (Error{"Network error: " + err}, ErrorTag{});
      }

      if (res->status >= 500)
      {
        spdlog::warn ("[llm_proxy] HTTP {}: {}", res->status, res->body);
        if (attempt < kMaxAttempts - 1)
        {
          std::this_thread::sleep_for (std::chrono::milliseconds (500));
          continue;
        }
        return Result<LlmResponse> (
          Error{"HTTP " + std::to_string (res->status) + ": " + res->body},
          ErrorTag{});
      }

      if (res->status >= 400)
      {
        spdlog::error ("[llm_proxy] HTTP client error {}: {}", res->status,
                       res->body);
        return Result<LlmResponse> (
          Error{"HTTP " + std::to_string (res->status) + ": " + res->body},
          ErrorTag{});
      }

      // Parse response
      rapidjson::Document d;
      d.Parse (res->body.c_str ());
      if (d.HasParseError ())
        return Result<LlmResponse> (
          Error{std::string ("JSON parse error: ")
                + rapidjson::GetParseError_En (d.GetParseError ())},
          ErrorTag{});

      auto content_result = is_anthropic ? extract_anthropic_content (d)
                                         : extract_openai_content (d);

      if (!content_result.ok)
        return Result<LlmResponse> (Error{content_result.error}, ErrorTag{});

      LlmResponse resp;
      resp.content = std::move (content_result.value);

      // Extract token usage (OpenAI-compatible only; Anthropic TBD).
      if (!is_anthropic)
        extract_openai_usage (d, resp.prompt_tokens, resp.completion_tokens);

      // A completion cut off at max_tokens is not a usable result: every
      // caller parses it as JSON, fails, and (before this check) the step
      // was retried with the identical budget -- deterministic truncation,
      // paid for on every attempt. Surface it as an explicit error instead.
      {
        const char *truncated_by = nullptr;
        if (is_anthropic)
        {
          if (d.HasMember ("stop_reason") && d["stop_reason"].IsString ()
              && std::string (d["stop_reason"].GetString ()) == "max_tokens")
            truncated_by = "stop_reason=max_tokens";
        }
        else if (d.HasMember ("choices") && d["choices"].IsArray ()
                 && d["choices"].Size () > 0
                 && d["choices"][0].HasMember ("finish_reason")
                 && d["choices"][0]["finish_reason"].IsString ()
                 && std::string (d["choices"][0]["finish_reason"].GetString ())
                      == "length")
          truncated_by = "finish_reason=length";
        if (truncated_by)
        {
          spdlog::error ("[llm_proxy] completion truncated ({}): "
                         "max_tokens={} completion_tokens={}",
                         truncated_by, req.max_tokens,
                         resp.completion_tokens);
          return Result<LlmResponse> (
            Error{"LLM output truncated at max_tokens="
                  + std::to_string (req.max_tokens) + " ("
                  + truncated_by + ")"},
            ErrorTag{});
        }
      }

      spdlog::debug ("[llm_proxy] response ({} chars, tokens: {}p+{}c)",
                     resp.content.size (),
                     resp.prompt_tokens, resp.completion_tokens);
      return Result<LlmResponse> (std::move (resp));
    }

    return Result<LlmResponse> (Error{"Max attempts exceeded"}, ErrorTag{});
  }

  // ─────────────────────────────────────────────────────────────────────────────
  // LlmProxy public interface
  // ─────────────────────────────────────────────────────────────────────────────

  std::future<Result<LlmResponse>> LlmProxy::enqueue (LlmRequest req)
  {
    LlmWorkItem item;
    item.request = std::move (req);
    auto fut = item.promise.get_future ();
    {
      std::lock_guard<std::mutex> lk (mtx_);
      queue_.push (std::move (item));
    }
    cv_.notify_one ();
    return fut;
  }

  void LlmProxy::worker_loop ()
  {
    // Clean up OpenSSL thread-local state when this thread exits.
    struct SslCleanup
    {
      ~SslCleanup ()
      {
        OPENSSL_thread_stop ();
      }
    } ssl_cleanup;

    while (true)
    {
      LlmWorkItem item;
      {
        std::unique_lock<std::mutex> lk (mtx_);
        cv_.wait (lk, [this] { return stop_ || !queue_.empty (); });
        if (stop_ && queue_.empty ())
          return;
        item = std::move (queue_.front ());
        queue_.pop ();
      }

      try
      {
        auto res = perform_call (item.request, timeout_s_,
                                 rate_limit_max_wait_s_);
        item.promise.set_value (std::move (res));
      }
      catch (const std::exception &e)
      {
        spdlog::error ("[llm_proxy] exception in worker: {}", e.what ());
        item.promise.set_exception (std::current_exception ());
      }
      catch (...)
      {
        spdlog::error ("[llm_proxy] unknown exception in worker");
        item.promise.set_exception (std::current_exception ());
      }
    }
  }

} // namespace agentos
