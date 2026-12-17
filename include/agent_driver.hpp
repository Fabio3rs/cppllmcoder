#pragma once

// agent_driver.hpp
//
// Protótipo de controle thread-safe para múltiplos agentes + TUI.
//
// Modelo de threading:
//   - Cada Agent roda em sua própria thread (AgentThread)
//   - A TUI roda na main thread (FTXUI exige isso)
//   - Comunicação Agent → TUI via AgentEventBus (fila sincronizada)
//   - Comunicação TUI → Agent via IAgentDriver (atomic stop + injeção mutex)
//
// Fluxo de dados:
//
//   [AgentThread N]
//       run_loop()
//           ├─ checa driver.stop_requested()       ← atomic, sem lock
//           ├─ checa driver.next_injection()        ← mutex leve
//           ├─ stream tokens → driver.on_token()   ← posta em EventBus
//           └─ driver.on_turn_complete()            ← posta em EventBus
//
//   [MainThread / TUI]
//       loop FTXUI
//           └─ drena EventBus → atualiza componentes FTXUI
//
// Nenhum dado de UI é tocado pelas threads de agente diretamente.

#include "blocking_queue.hpp"
#include "lua_stats.hpp"
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

// ─────────────────────────────────────────────────────────────────────────────
// Eventos que o agente emite para a TUI (ou outro consumidor)
// ─────────────────────────────────────────────────────────────────────────────

struct EvToken {
    std::string agent_id;
    std::string text; // chunk SSE
};

struct EvTurnComplete {
    std::string agent_id;
    std::string full_response;
};

struct EvToolCall {
    std::string agent_id;
    std::string tool_name;
    std::string args_json;
    bool success = false;
    std::string summary;
};

struct EvAgentFinished {
    std::string agent_id;
    std::string final_output;
};

struct EvAgentError {
    std::string agent_id;
    std::string error;
};

struct EvRetry {
    std::string agent_id;
    int attempt = 0;
};

struct EvSubAgentFeedback {
    std::string agent_id;
    std::string parent_id;
    std::string text;
    bool inject_parent = true;
};

enum class AgentActivity {
    Idle,
    Generating,
    ExecutingLua,
    ExecutingTool,
    WaitingForApproval,
    UpdatingMcp,
    Cancelling
};

struct EvMessageConsumed {
    std::string agent_id;
    std::uint64_t turn_id;
    std::uint64_t message_id;
    std::string content;
};
struct EvInferenceStarted {
    std::string agent_id;
    std::uint64_t turn_id;
    std::uint64_t inference_id;
};
struct EvRuntimeTurnEnded {
    std::string agent_id;
    std::uint64_t turn_id;
    bool cancelled;
    std::string error;
};
struct EvRuntimeChanged {};

using AgentEvent =
    std::variant<EvToken, EvTurnComplete, EvToolCall, EvAgentFinished,
                 EvAgentError, EvRetry, EvSubAgentFeedback, EvMessageConsumed,
                 EvInferenceStarted, EvRuntimeTurnEnded, EvRuntimeChanged>;

enum class AgentState { Running, Waiting, Finished, Errored };

struct AgentStatus {
    std::string agent_id;
    std::optional<std::string> parent_id;
    AgentState state = AgentState::Running;
    std::string last_error{};
    std::chrono::milliseconds runtime_ms{0}; // steady-derived, monotonic
    std::chrono::system_clock::time_point started_at{};
    std::optional<std::chrono::system_clock::time_point> finished_at{};
};

// ─────────────────────────────────────────────────────────────────────────────
// Bus de eventos: thread-safe, drenado pela TUI na main thread
// ─────────────────────────────────────────────────────────────────────────────

using AgentEventBus = BlockingQueue<AgentEvent>;

// ─────────────────────────────────────────────────────────────────────────────
// Interface que o Agent::run_loop() usa para controle e I/O
// ─────────────────────────────────────────────────────────────────────────────

class IAgentDriver {
  public:
    virtual ~IAgentDriver() = default;

    // Chamados pelo agente durante o loop ReAct ──────────────────────────────

    // Chunk de token do stream SSE
    virtual void on_token(std::string_view token) = 0;

    // Resposta completa de um turno (após acumular todos os chunks)
    virtual void on_turn_complete(std::string_view response) = 0;

    // Chamado pelo ChatStreamer *antes* de cada nova tentativa após falha.
    // `attempt` é o índice 0-based da tentativa *que está prestes a começar*
    // (portanto 1 na primeira retry, 2 na segunda, …).
    //
    // Contrato importante: tokens parciais de tentativas anteriores podem ter
    // sido entregues via on_token() antes que o erro fosse detectado
    // (tipicamente em falhas de rede mid-stream). O driver é responsável por
    // descartar/sobrescrever esse conteúdo parcial se necessário.
    // Drivers simples (CLI, log) podem ignorar; drivers TUI devem limpar o
    // buffer de streaming do turno atual.
    //
    // Implementação padrão: no-op (não quebra implementações existentes).
    virtual void on_activity(AgentActivity, std::string_view = {}) {}
    virtual void on_lua_stats(const LuaStats &) {}
    virtual void on_inference_start() {}
    virtual void on_inference_failed(std::string_view) {}
    virtual void on_retry(int /*attempt*/) {}

    // Resultado de uma tool call (para telemetria/TUI)
    virtual void on_tool_result(std::string_view tool_name, bool success,
                                std::string_view summary) = 0;

    // Controle ───────────────────────────────────────────────────────────────

    // Hard stop: o loop checa isso entre rodadas do ReAct.
    // Implementado com atomic — sem lock, seguro chamar de qualquer thread.
    virtual std::stop_token turnToken() const { return {}; }
    virtual bool stop_requested() const = 0;
    virtual void request_stop() = 0;

    // Soft stop / message injection: injeta input no próximo turno.
    // Retorna nullopt se não há injeção pendente.
    virtual std::optional<std::string> next_injection() = 0;
    virtual void inject(std::string message) = 0;

    // Timeout opcional para sub-agentes automáticos.
    virtual std::optional<std::chrono::milliseconds> timeout() const = 0;

    // Critério de parada para AutoDriver (ex: N turnos sem <code>).
    // Retorna true se o agente deve encerrar normalmente.
    virtual bool should_finish(int idle_turns) const = 0;
};

// ─────────────────────────────────────────────────────────────────────────────
// Driver para agente interativo (TUI / usuário humano)
// ─────────────────────────────────────────────────────────────────────────────

class InteractiveDriver final : public IAgentDriver {
  public:
    explicit InteractiveDriver(std::shared_ptr<AgentEventBus> bus,
                               std::string agent_id)
        : bus_(std::move(bus)), agent_id_(std::move(agent_id)) {}

    void on_token(std::string_view token) override {
        bus_->post(EvToken{agent_id_, std::string(token)});
    }

    void on_turn_complete(std::string_view response) override {
        bus_->post(EvTurnComplete{agent_id_, std::string(response)});
    }

    void on_tool_result(std::string_view tool_name, bool success,
                        std::string_view summary) override {
        bus_->post(EvToolCall{agent_id_,
                              std::string(tool_name),
                              {},
                              success,
                              std::string(summary)});
    }

    bool stop_requested() const override {
        return stop_.load(std::memory_order_relaxed);
    }

    void request_stop() override {
        stop_.store(true, std::memory_order_relaxed);
    }

    std::optional<std::string> next_injection() override {
        return inject_queue_.try_pop();
    }

    void inject(std::string message) override {
        inject_queue_.post(std::move(message));
    }

    // Interativo: sem timeout, sem critério automático de parada
    std::optional<std::chrono::milliseconds> timeout() const override {
        return std::nullopt;
    }

    bool should_finish(int /*idle_turns*/) const override { return false; }

  private:
    std::shared_ptr<AgentEventBus> bus_;
    std::string agent_id_;
    std::atomic<bool> stop_{false};
    BlockingQueue<std::string> inject_queue_;
};

// ─────────────────────────────────────────────────────────────────────────────
// Driver para sub-agente automático (sem TUI, roda até conclusão)
// ─────────────────────────────────────────────────────────────────────────────

class AutoDriver final : public IAgentDriver {
  public:
    struct Config {
        int max_idle_turns = 3; // Para após N turnos sem <code>
        std::optional<std::chrono::milliseconds> timeout = std::nullopt;
    };

    explicit AutoDriver(std::shared_ptr<AgentEventBus> bus,
                        std::string agent_id, Config cfg);

    void on_token(std::string_view token) override {
        // Sub-agentes também postam tokens — a TUI pode mostrar numa aba
        bus_->post(EvToken{agent_id_, std::string(token)});
    }

    void on_turn_complete(std::string_view response) override {
        bus_->post(EvTurnComplete{agent_id_, std::string(response)});
    }

    void on_tool_result(std::string_view tool_name, bool success,
                        std::string_view summary) override {
        bus_->post(EvToolCall{agent_id_,
                              std::string(tool_name),
                              {},
                              success,
                              std::string(summary)});
    }

    bool stop_requested() const override {
        return stop_.load(std::memory_order_relaxed);
    }

    void request_stop() override {
        stop_.store(true, std::memory_order_relaxed);
    }

    std::optional<std::string> next_injection() override {
        return inject_queue_.try_pop();
    }

    void inject(std::string message) override {
        inject_queue_.post(std::move(message));
    }

    std::optional<std::chrono::milliseconds> timeout() const override {
        return cfg_.timeout;
    }

    bool should_finish(int idle_turns) const override {
        return idle_turns >= cfg_.max_idle_turns;
    }

  private:
    std::shared_ptr<AgentEventBus> bus_;
    std::string agent_id_;
    Config cfg_;
    std::atomic<bool> stop_{false};
    BlockingQueue<std::string> inject_queue_;
};

inline AutoDriver::AutoDriver(std::shared_ptr<AgentEventBus> bus,
                              std::string agent_id, Config cfg)
    : bus_(std::move(bus)), agent_id_(std::move(agent_id)),
      cfg_(std::move(cfg)) {}

// ─────────────────────────────────────────────────────────────────────────────
// Driver para sub-agente com feedback ao pai.
// Mantém o mesmo modelo de injeção em fila, mas emite eventos de feedback para
// o bus e pode encaminhar uma versão resumida do turno ao agente pai.
// ─────────────────────────────────────────────────────────────────────────────

class SubAgentDriver final : public IAgentDriver {
  public:
    struct Config {
        int max_idle_turns = 3;
        std::optional<std::chrono::milliseconds> timeout = std::nullopt;
        std::string parent_id;
        std::function<void(std::string_view)> parent_inject;
        std::function<std::string(std::string_view)> feedback_formatter;
    };

    explicit SubAgentDriver(std::shared_ptr<AgentEventBus> bus,
                            std::string agent_id, Config cfg);

    void on_token(std::string_view token) override;
    void on_turn_complete(std::string_view response) override;
    void on_tool_result(std::string_view tool_name, bool success,
                        std::string_view summary) override;
    void on_retry(int attempt) override;

    bool stop_requested() const override;
    void request_stop() override;

    std::optional<std::string> next_injection() override;
    void inject(std::string message) override;

    std::optional<std::chrono::milliseconds> timeout() const override;
    bool should_finish(int idle_turns) const override;

  private:
    void maybe_forward_feedback(std::string_view text);

    std::shared_ptr<AgentEventBus> bus_;
    std::string agent_id_;
    Config cfg_;
    std::atomic<bool> stop_{false};
    BlockingQueue<std::string> inject_queue_;
};

inline SubAgentDriver::SubAgentDriver(std::shared_ptr<AgentEventBus> bus,
                                      std::string agent_id, Config cfg)
    : bus_(std::move(bus)), agent_id_(std::move(agent_id)),
      cfg_(std::move(cfg)) {}

inline void SubAgentDriver::on_token(std::string_view token) {
    bus_->post(EvToken{agent_id_, std::string(token)});
}

inline void SubAgentDriver::maybe_forward_feedback(std::string_view text) {
    if (cfg_.parent_inject) {
        cfg_.parent_inject(text);
    }
    bus_->post(
        EvSubAgentFeedback{agent_id_, cfg_.parent_id, std::string(text), true});
}

inline void SubAgentDriver::on_turn_complete(std::string_view response) {
    bus_->post(EvTurnComplete{agent_id_, std::string(response)});
    maybe_forward_feedback(cfg_.feedback_formatter
                               ? cfg_.feedback_formatter(response)
                               : std::string(response));
}

inline void SubAgentDriver::on_tool_result(std::string_view tool_name,
                                           bool success,
                                           std::string_view summary) {
    bus_->post(EvToolCall{
        agent_id_, std::string(tool_name), {}, success, std::string(summary)});
    if (!summary.empty()) {
        maybe_forward_feedback(summary);
    }
}

inline void SubAgentDriver::on_retry(int attempt) {
    bus_->post(EvRetry{agent_id_, attempt});
}

inline bool SubAgentDriver::stop_requested() const {
    return stop_.load(std::memory_order_relaxed);
}

inline void SubAgentDriver::request_stop() {
    stop_.store(true, std::memory_order_relaxed);
}

inline std::optional<std::string> SubAgentDriver::next_injection() {
    return inject_queue_.try_pop();
}

inline void SubAgentDriver::inject(std::string message) {
    inject_queue_.post(std::move(message));
}

inline std::optional<std::chrono::milliseconds>
SubAgentDriver::timeout() const {
    return cfg_.timeout;
}

inline bool SubAgentDriver::should_finish(int idle_turns) const {
    return idle_turns >= cfg_.max_idle_turns;
}

// ─────────────────────────────────────────────────────────────────────────────
// AgentHandle: representa um agente rodando em background
// Retornado pelo AgentManager ao spawnar
// ─────────────────────────────────────────────────────────────────────────────

class AgentHandle {
  public:
    AgentHandle(std::string id, std::shared_ptr<IAgentDriver> driver,
                std::shared_future<std::string> result)
        : id_(std::move(id)), driver_(std::move(driver)),
          result_(std::move(result)) {}

    // Non-copyable, movable
    AgentHandle(const AgentHandle &) = delete;
    AgentHandle &operator=(const AgentHandle &) = delete;
    AgentHandle(AgentHandle &&) = default;
    AgentHandle &operator=(AgentHandle &&) = default;

    const std::string &id() const { return id_; }

    void stop() { driver_->request_stop(); }

    void inject(std::string msg) { driver_->inject(std::move(msg)); }

    // Bloqueia até o agente terminar e retorna o output final.
    // Lança se o agente terminou com erro.
    std::string collect() { return result_.get(); }

    bool is_done() const {
        return result_.wait_for(std::chrono::seconds(0)) ==
               std::future_status::ready;
    }

  private:
    std::string id_;
    std::shared_ptr<IAgentDriver> driver_;
    std::shared_future<std::string> result_;
};

// ─────────────────────────────────────────────────────────────────────────────
// AgentManager: spawna e rastreia agentes
// ─────────────────────────────────────────────────────────────────────────────

class AgentRuntime;

class AgentManager {
  public:
    explicit AgentManager(std::shared_ptr<AgentEventBus> bus)
        : bus_(std::move(bus)) {}
    ~AgentManager();

    struct SubAgentDispatchHooks {
        std::function<void(std::string_view)> parent_inject;
        std::function<std::string(std::string_view)> feedback_formatter;
    };

    AgentHandle attach(std::shared_ptr<AgentRuntime> runtime,
                       std::optional<std::string> parent = {});
    AgentHandle spawn_auto(std::string id, AutoDriver::Config cfg,
                           std::function<std::string(IAgentDriver &)> task,
                           std::optional<std::string> parent = {});
    AgentHandle spawn_subagent(std::string id, SubAgentDriver::Config cfg,
                               std::function<std::string(IAgentDriver &)> task,
                               std::optional<std::string> parent = {});
    std::shared_ptr<InteractiveDriver>
    spawn_interactive(std::string id, std::function<void(IAgentDriver &)> task,
                      std::optional<std::string> parent = {});

    bool park_agent(std::string_view id, std::string reason = {});
    bool wake_agent(std::string_view id);
    std::optional<std::string> waiting_reason(std::string_view id) const;
    std::optional<AgentStatus> status(std::string_view id) const;
    std::vector<std::string> children_of(std::string_view parent) const;
    std::vector<AgentStatus> list() const;
    bool inject_into(std::string_view id, std::string message) const;
    bool request_stop(std::string_view id) const;

  private:
    struct Record {
        AgentStatus status;
        std::chrono::steady_clock::time_point started =
            std::chrono::steady_clock::now();
        std::string reason;
        std::shared_ptr<IAgentDriver> driver;
        std::shared_ptr<AgentRuntime> runtime;
        std::jthread worker;
    };

    AgentHandle spawn(std::string id, std::shared_ptr<IAgentDriver> driver,
                      std::function<std::string(IAgentDriver &)> task,
                      std::optional<std::string> parent);
    Record &insert(std::string id, std::shared_ptr<IAgentDriver> driver,
                   std::optional<std::string> parent);
    Record *find(std::string_view id) const;
    static AgentStatus snapshot(const Record &record);

    std::shared_ptr<AgentEventBus> bus_;
    mutable std::mutex mutex_;
    std::unordered_map<std::string, std::unique_ptr<Record>> registry_;
    bool closing_ = false;
};
