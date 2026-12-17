#include "stdafx.hpp"

#include "agent_driver.hpp"
#include "llm/retry_policy.hpp"
#include "llm_chat_streamer.hpp"

#include <chrono>
#include <thread>

namespace llm {

std::string ChatStreamer::stream(nlohmann::json request, IAgentDriver &driver,
                                 Usage *usage_out) {
    return streamReply(std::move(request), driver, app::ToolMode::Tagged,
                       usage_out).text;
}

ModelReply ChatStreamer::streamReply(nlohmann::json request, IAgentDriver &driver,
                                     app::ToolMode mode, Usage *usage_out) {
    const bool responses = mode == app::ToolMode::Responses;
    for (int attempt = 0; attempt < retry_cfg_.max_attempts; ++attempt) {
        Usage local_usage{};
        bool got_usage = false;
        if (driver.stop_requested()) {
            break;
        }

        control_.store(openai::StreamControl::Continue);
        LuaStream parser(mode);
        ModelReply result;
        std::string response_buf;
        bool saw_error = false;
        openai::StreamError last_error{};

        openai::CategoryChat::StreamCallbacks cb{
            // on_data
            [&](const nlohmann::json &chunk) -> openai::StreamControl {
                const auto &root = responses && chunk.contains("response")
                                       ? chunk.at("response") : chunk;
                if (root.contains("usage") && root.at("usage").is_object()) {
                    const auto &u = root.at("usage");
                    local_usage.prompt_tokens = u.value(responses ? "input_tokens" : "prompt_tokens", -1);
                    local_usage.completion_tokens = u.value(responses ? "output_tokens" : "completion_tokens", -1);
                    local_usage.total_tokens = u.value("total_tokens", -1);
                    got_usage = true;
                }
                auto piece = parser.append(chunk);
                if (!piece.empty()) {
                    response_buf += piece;
                    driver.on_token(piece);
                }
                if (driver.stop_requested()) {
                    control_.store(openai::StreamControl::Stop);
                }
                return control_.load();
            },
            // on_done — only fire on the final successful attempt
            [&] { /* handled after the loop */ },
            // on_error — capture error context for classification
            [&](const openai::StreamError &err) {
                saw_error = true;
                last_error = err;
            },
            // control
            [&] {
                return driver.stop_requested() ? openai::StreamControl::Stop
                                               : control_.load();
            }};

        try {
            if (responses)
                client_.stream("responses", request, cb);
            else
                client_.chat.stream(request, cb);
            if (!saw_error && !driver.stop_requested())
                result = parser.finish();
        } catch (const std::exception &e) {
            saw_error = true;
            last_error.message = e.what();
            last_error.http_code = 400; // local decoding errors are not retryable
        }

        // openai-cpp reports intentional stops through on_error. Preserve the
        // partial reply without classifying cancellation as a retryable error.
        if (driver.stop_requested() || (saw_error && last_error.cancelled)) {
            driver.on_turn_complete(response_buf);
            result.text = std::move(response_buf);
            return result;
        }

        // ── Success ─────────────────────────────────────────────────────────
        if (!saw_error) {
            if (response_buf.empty() && responses)
                response_buf = result.text + result.code;
            driver.on_turn_complete(response_buf);
            if (usage_out && got_usage) {
                *usage_out = local_usage;
            }
            return result;
        }

        // ── Classify error ───────────────────────────────────────────────────
        const auto decision =
            llm::classify(last_error.http_code, last_error.raw_body,
                          last_error.retry_after_seconds, attempt, retry_cfg_);

        const bool is_last_attempt = (attempt + 1 >= retry_cfg_.max_attempts);

        if (decision.outcome != RetryOutcome::Retry || is_last_attempt) {
            // Non-retryable or exhausted — surface to driver and return.
            const std::string prefix =
                decision.outcome == RetryOutcome::StopBillingOrQuota
                    ? "[quota/billing] "
                : decision.outcome == RetryOutcome::StopUserAction
                    ? "[auth/config] "
                : is_last_attempt ? "[retry exhausted] "
                                  : "[error] ";
            driver.on_inference_failed(prefix + last_error.message);
            driver.on_token(prefix + last_error.message);
            driver.on_turn_complete(response_buf);
            result.text = std::move(response_buf);
            return result;
        }

        // ── Wait with interruptible sleep ────────────────────────────────────
        const auto wake_at = std::chrono::steady_clock::now() + decision.delay;
        while (std::chrono::steady_clock::now() < wake_at) {
            if (driver.stop_requested()) {
                return {};
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{50});
        }

        // Notify driver that a new attempt is starting.
        //
        // PARTIAL TOKEN WARNING: if the previous attempt failed mid-stream
        // (e.g. TCP reset after some chunks), on_token() will already have
        // been called with those partial chunks. response_buf is discarded
        // here, but the driver may have already rendered that content (e.g.
        // a TUI has already displayed it). on_retry() gives drivers a chance
        // to clear/overwrite the partial output. Drivers that don't need
        // visual cleanup can leave the default no-op implementation.
        //
        // In practice, most retryable errors (401, 429, 500) are returned by
        // the server before any content chunks, so no tokens are forwarded
        // before the error in the typical case.
        driver.on_retry(attempt + 1);
        // response_buf is discarded (partial tokens dropped); next iteration
        // starts a fresh attempt.
    }

    // Only reached if stop_requested() interrupted the retry loop before any
    // successful attempt — the last response_buf was local and already dropped.
    return {};
}

} // namespace llm
