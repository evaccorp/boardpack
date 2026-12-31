// Universal Native C++20 Bot Bridge for BoardPack (`/boardpack/match/1`).
//
// Supports all three connection modes:
//   1. Browser-Paired Mode:
//      - Local WebSocket (`--pair bplocal1_...` or `--listen [--port N] [--token HEX] --game <id>`)
//      - Encrypted iroh QUIC (`--pair bpbot1_...`)
//   2. Direct Headless Guest Mode (`--join <bp1_...>` or positional `<bp1_...>`
//      or `--peer <64hex> --relay <https://...> --game <id>`)
//   3. Direct Headless Host Mode (`--host --game <id> ...`)

#include <atomic>
#include <charconv>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "engine/net/bridge/bridge_tokens.h"
#include "engine/net/bridge/engine_worker.h"
#include "engine/net/bridge/headless_guest.h"
#include "engine/net/bridge/headless_host.h"
#include "engine/net/bridge/json_util.h"
#include "engine/net/bridge/paired_session.h"
#include "engine/net/bridge_protocols/protocol_adapter.h"
#include "engine/net/bridge_rules/bridge_rules.h"
#include "iroh/iroh.hpp"

namespace {

using namespace bp::bridge;

std::atomic<bool> g_stop_requested{false};

extern "C" void HandleStopSignal(int /*sig*/) {
  g_stop_requested.store(true, std::memory_order_relaxed);
}

enum class BridgeCliMode {
  kNone,
  kPairLocalWs,
  kPairIroh,
  kListenLocalWs,
  kHeadlessGuest,
  kHeadlessHost,
};

// Splits a command string into argv tokens respecting single and double quotes
// while preserving unquoted Windows backslash path separators. If the entire
// raw string resolves to an existing file on disk (e.g. a path containing
// spaces on Windows), keeps it intact as a single argv[0] element.
std::vector<std::string> SplitCommandString(std::string_view raw) {
  const std::string_view trimmed = TrimAsciiWhitespace(raw);
  if (trimmed.empty()) return {};

  std::error_code fs_ec;
  if (std::filesystem::exists(std::filesystem::path(trimmed), fs_ec) &&
      !std::filesystem::is_directory(std::filesystem::path(trimmed), fs_ec)) {
    return {std::string(trimmed)};
  }

  std::vector<std::string> tokens;
  std::string cur;
  bool in_single = false;
  bool in_double = false;
  bool has_token = false;

  for (size_t i = 0; i < trimmed.size(); ++i) {
    const char c = trimmed[i];
    if (in_single) {
      if (c == '\'') {
        in_single = false;
      } else {
        cur.push_back(c);
      }
      continue;
    }
    if (in_double) {
      if (c == '"') {
        in_double = false;
      } else if (c == '\\' && i + 1 < trimmed.size() &&
                 (trimmed[i + 1] == '"' || trimmed[i + 1] == '\\')) {
        cur.push_back(trimmed[++i]);
      } else {
        cur.push_back(c);
      }
      continue;
    }
    if (c == '\'') {
      in_single = true;
      has_token = true;
    } else if (c == '"') {
      in_double = true;
      has_token = true;
    } else if (std::isspace(static_cast<unsigned char>(c)) != 0) {
      if (has_token || !cur.empty()) {
        tokens.push_back(std::move(cur));
        cur.clear();
        has_token = false;
      }
    } else {
      cur.push_back(c);
      has_token = true;
    }
  }
  if (has_token || !cur.empty()) {
    tokens.push_back(std::move(cur));
  }
  return tokens;
}

bool ParseBoolFlag(std::string_view raw, bool& out) {
  const std::string s = AsciiToLower(TrimAsciiWhitespace(raw));
  if (s == "1" || s == "true" || s == "yes" || s == "on") {
    out = true;
    return true;
  }
  if (s == "0" || s == "false" || s == "no" || s == "off") {
    out = false;
    return true;
  }
  return false;
}

bool ParseInt64Flag(std::string_view raw, int64_t& out) {
  const std::string_view s = TrimAsciiWhitespace(raw);
  if (s.empty()) return false;
  auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), out);
  return ec == std::errc{} && ptr == s.data() + s.size();
}

std::optional<EngineProtocol> ResolveProtocolFlag(std::string_view proto_raw,
                                                  std::string_view game_id) {
  const std::string lower = AsciiToLower(TrimAsciiWhitespace(proto_raw));
  if (lower == "auto") {
    if (game_id == "chess") return EngineProtocol::kUci;
    if (game_id == "go9" || game_id == "go13" || game_id == "go19") {
      return EngineProtocol::kGtp;
    }
    if (game_id == "hex9" || game_id == "hex11") {
      return EngineProtocol::kHexGtp;
    }
    if (game_id == "tak") return EngineProtocol::kTei;
    if (game_id == "othello") return EngineProtocol::kOthelloGtp;
    return EngineProtocol::kNdjson;
  }
  return ParseEngineProtocol(lower, game_id);
}

void PrintUsage(const char* argv0) {
  std::printf(
      "BoardPack Universal Native Bot Bridge (C++20)\n\n"
      "Usage:\n"
      "  1. Browser-Paired Mode (Local WebSocket or Encrypted iroh QUIC):\n"
      "     %s --pair <bplocal1_...|bpbot1_...> --protocol <ndjson|uci|gtp|hex-gtp|tei|othello-gtp> --cmd \"<command...>\" [--arg ...] [--name ...] [--uci-opt K=V] [--timeout-ms N]\n"
      "     %s --listen [--port N] [--token 32HEX] --game <id> --protocol <...> --cmd \"<command...>\"\n\n"
      "  2. Direct Headless Guest Mode:\n"
      "     %s --join <bp1_...|#join=bp1_...> --protocol <...> --cmd \"<command...>\" [--name ...] [--auto-rematch]\n"
      "     %s --peer <64hex> --relay <https://...> --game <id> --protocol <...> --cmd \"<command...>\"\n\n"
      "  3. Direct Headless Host Mode:\n"
      "     %s --host --game <id> --protocol <...> --cmd \"<command...>\" [--side 1|2] [--name ...] [--clock 3+2|untimed|...] [--go-rules chinese|japanese] [--policy fair|open] [--relay auto|use1-1|usw1-1|euc1-1|aps1-1|https://...] [--allow-spectators 1|0]\n",
      argv0, argv0, argv0, argv0, argv0);
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    PrintUsage(argv[0]);
    return 1;
  }

  std::signal(SIGINT, HandleStopSignal);
#ifdef SIGTERM
  std::signal(SIGTERM, HandleStopSignal);
#endif

  bool flag_listen = false;
  bool flag_host = false;
  std::string pair_arg;
  std::string join_arg;
  std::string peer_hex;
  std::string relay_arg;
  std::string game_id;
  std::string protocol_str;
  std::string cmd_str;
  std::vector<std::string> extra_args;
  std::string custom_name;
  std::vector<std::pair<std::string, std::string>> uci_options;
  int64_t timeout_ms = 0;

  int64_t listen_port = 0;
  std::string listen_token;

  bool auto_rematch = false;
  int host_side = 1;
  std::string clock_str = "untimed";
  std::string go_rules_str;
  std::string policy_str = "fair";
  bool allow_spectators = true;
  int max_spectators = kDefaultMaxSpectators;
  bool allow_ai_seats = true;
  bool wait_start = false;
  bool exit_after_match = false;
  bool enable_pkarr = true;

  for (int i = 1; i < argc; ++i) {
    const std::string_view arg(argv[i]);
    if (arg == "--help" || arg == "-h") {
      PrintUsage(argv[0]);
      return 0;
    } else if (arg == "--") {
      for (int j = i + 1; j < argc; ++j) {
        extra_args.emplace_back(argv[j]);
      }
      break;
    } else if (arg == "--pair" && i + 1 < argc) {
      pair_arg = argv[++i];
    } else if (arg == "--listen") {
      flag_listen = true;
    } else if (arg == "--port" && i + 1 < argc) {
      if (!ParseInt64Flag(argv[++i], listen_port) || listen_port < 0 ||
          listen_port > 65535 || (listen_port > 0 && listen_port < 1024)) {
        std::fprintf(stderr, "Error: --port must be 0 or in 1024..65535\n");
        return 1;
      }
    } else if (arg == "--token" && i + 1 < argc) {
      listen_token = argv[++i];
    } else if (arg == "--join" && i + 1 < argc) {
      join_arg = argv[++i];
    } else if (arg == "--host") {
      flag_host = true;
    } else if (arg == "--peer" && i + 1 < argc) {
      peer_hex = argv[++i];
    } else if (arg == "--relay" && i + 1 < argc) {
      relay_arg = argv[++i];
    } else if (arg == "--game" && i + 1 < argc) {
      game_id = AsciiToLower(argv[++i]);
    } else if (arg == "--protocol" && i + 1 < argc) {
      protocol_str = argv[++i];
    } else if (arg == "--cmd" && i + 1 < argc) {
      cmd_str = argv[++i];
    } else if (arg == "--arg" && i + 1 < argc) {
      extra_args.emplace_back(argv[++i]);
    } else if (arg == "--name" && i + 1 < argc) {
      custom_name = argv[++i];
    } else if (arg == "--uci-opt" && i + 1 < argc) {
      const std::string_view kv(argv[++i]);
      const size_t eq = kv.find('=');
      if (eq == std::string_view::npos || eq == 0) {
        std::fprintf(stderr, "Error: --uci-opt expects KEY=VALUE (got '%s')\n",
                     std::string(kv).c_str());
        return 1;
      }
      uci_options.emplace_back(std::string(kv.substr(0, eq)),
                               std::string(kv.substr(eq + 1)));
    } else if (arg == "--timeout-ms" && i + 1 < argc) {
      if (!ParseInt64Flag(argv[++i], timeout_ms) || timeout_ms < 0) {
        std::fprintf(stderr, "Error: --timeout-ms must be >= 0\n");
        return 1;
      }
    } else if (arg == "--auto-rematch") {
      auto_rematch = true;
    } else if (arg == "--side" && i + 1 < argc) {
      int64_t s = 0;
      if (!ParseInt64Flag(argv[++i], s) || (s != 1 && s != 2)) {
        std::fprintf(stderr, "Error: --side must be 1 or 2\n");
        return 1;
      }
      host_side = static_cast<int>(s);
    } else if (arg == "--clock" && i + 1 < argc) {
      clock_str = argv[++i];
    } else if (arg == "--go-rules" && i + 1 < argc) {
      go_rules_str = argv[++i];
    } else if (arg == "--policy" && i + 1 < argc) {
      policy_str = AsciiToLower(argv[++i]);
      if (policy_str != "fair" && policy_str != "open") {
        std::fprintf(stderr, "Error: --policy must be 'fair' or 'open'\n");
        return 1;
      }
    } else if (arg == "--allow-spectators" && i + 1 < argc) {
      if (!ParseBoolFlag(argv[++i], allow_spectators)) {
        std::fprintf(stderr, "Error: --allow-spectators expects 1 or 0\n");
        return 1;
      }
    } else if (arg == "--max-spectators" && i + 1 < argc) {
      int64_t ms = 0;
      if (!ParseInt64Flag(argv[++i], ms) || ms < 1 ||
          ms > kMaxSpectatorsLimit) {
        std::fprintf(stderr, "Error: --max-spectators must be 1..%d\n",
                     kMaxSpectatorsLimit);
        return 1;
      }
      max_spectators = static_cast<int>(ms);
    } else if (arg == "--allow-ai" && i + 1 < argc) {
      if (!ParseBoolFlag(argv[++i], allow_ai_seats)) {
        std::fprintf(stderr, "Error: --allow-ai expects 1 or 0\n");
        return 1;
      }
    } else if (arg == "--pkarr" && i + 1 < argc) {
      if (!ParseBoolFlag(argv[++i], enable_pkarr)) {
        std::fprintf(stderr, "Error: --pkarr expects 1 or 0\n");
        return 1;
      }
    } else if (arg == "--wait-start") {
      wait_start = true;
    } else if (arg == "--exit-after-match") {
      exit_after_match = true;
    } else if (!arg.empty() && arg.front() != '-' && join_arg.empty()) {
      join_arg = std::string(arg);
    } else {
      std::fprintf(stderr, "Unknown or incomplete argument: %s\n", argv[i]);
      PrintUsage(argv[0]);
      return 1;
    }
  }

  // Determine connection mode cleanly (reject ambiguous combinations).
  int mode_count = 0;
  if (!pair_arg.empty()) ++mode_count;
  if (flag_listen) ++mode_count;
  if (flag_host) ++mode_count;
  if (!join_arg.empty() || !peer_hex.empty()) ++mode_count;
  if (mode_count != 1) {
    std::fprintf(
        stderr,
        "Error: specify exactly one mode: --pair, --listen, --join/<bp1_...>/--peer, or --host\n");
    PrintUsage(argv[0]);
    return 1;
  }

  BridgeCliMode mode = BridgeCliMode::kNone;
  std::optional<LocalBridgeToken> local_pair_tok;
  std::optional<IrohBridgeToken> iroh_pair_tok;
  std::optional<MatchInviteTicket> guest_ticket;

  std::string err;
  if (!pair_arg.empty()) {
    const std::string_view trimmed = TrimAsciiWhitespace(pair_arg);
    if (trimmed.rfind("bplocal1_", 0) == 0) {
      local_pair_tok = DecodeLocalBridgeToken(trimmed, err);
      if (!local_pair_tok.has_value()) {
        std::fprintf(stderr, "Invalid bplocal1 pairing token: %s\n",
                     err.c_str());
        return 1;
      }
      if (!game_id.empty() && game_id != local_pair_tok->game_id) {
        std::fprintf(stderr, "Error: --game %s conflicts with token game %s\n",
                     game_id.c_str(), local_pair_tok->game_id.c_str());
        return 1;
      }
      game_id = local_pair_tok->game_id;
      mode = BridgeCliMode::kPairLocalWs;
    } else if (trimmed.rfind("bpbot1_", 0) == 0) {
      iroh_pair_tok = DecodeIrohBridgeToken(trimmed, err);
      if (!iroh_pair_tok.has_value()) {
        std::fprintf(stderr, "Invalid bpbot1 pairing token: %s\n",
                     err.c_str());
        return 1;
      }
      if (!game_id.empty() && game_id != iroh_pair_tok->game_id) {
        std::fprintf(stderr, "Error: --game %s conflicts with token game %s\n",
                     game_id.c_str(), iroh_pair_tok->game_id.c_str());
        return 1;
      }
      game_id = iroh_pair_tok->game_id;
      mode = BridgeCliMode::kPairIroh;
    } else if (trimmed.rfind("ws://", 0) == 0) {
      if (game_id.empty()) {
        std::fprintf(
            stderr,
            "Error: --game <id> is required when pairing via ws://127.0.0.1 URL\n");
        return 1;
      }
      local_pair_tok = ParseLocalBridgeWsUrl(trimmed, game_id, err);
      if (!local_pair_tok.has_value()) {
        std::fprintf(stderr, "Invalid local bridge WS URL: %s\n", err.c_str());
        return 1;
      }
      mode = BridgeCliMode::kPairLocalWs;
    } else {
      std::fprintf(
          stderr,
          "Error: --pair expects bplocal1_... or bpbot1_... pairing token\n");
      return 1;
    }
  } else if (flag_listen) {
    if (game_id.empty()) {
      std::fprintf(stderr, "Error: --listen requires --game <id>\n");
      return 1;
    }
    if (!listen_token.empty() &&
        !NormalizeHexToken(listen_token, 32, 32).has_value()) {
      std::fprintf(stderr,
                   "Error: --token must be 32 hex characters (16 bytes)\n");
      return 1;
    }
    mode = BridgeCliMode::kListenLocalWs;
  } else if (flag_host) {
    if (game_id.empty()) {
      std::fprintf(stderr, "Error: --host requires --game <id>\n");
      return 1;
    }
    mode = BridgeCliMode::kHeadlessHost;
  } else {
    if (!join_arg.empty()) {
      guest_ticket = DecodeMatchTicket(join_arg, err);
      if (!guest_ticket.has_value()) {
        std::fprintf(stderr, "Invalid bp1 invite ticket: %s\n", err.c_str());
        return 1;
      }
      if (!game_id.empty() && game_id != guest_ticket->game_id) {
        std::fprintf(stderr, "Error: --game %s conflicts with ticket game %s\n",
                     game_id.c_str(), guest_ticket->game_id.c_str());
        return 1;
      }
      game_id = guest_ticket->game_id;
    } else {
      if (peer_hex.empty() || relay_arg.empty() || game_id.empty()) {
        std::fprintf(stderr,
                     "Error: direct dial requires --peer, --relay, and --game\n");
        return 1;
      }
      auto shape = LookupKnownGameShape(game_id);
      if (!shape.has_value()) {
        std::fprintf(stderr, "Error: unknown --game %s\n", game_id.c_str());
        return 1;
      }
      const std::string expanded = ExpandRelayFlagPreset(relay_arg);
      ValidatedRelayInfo rinfo;
      if (!ValidateRelayUrl(expanded, rinfo, err)) {
        std::fprintf(stderr, "Error: invalid --relay: %s\n", err.c_str());
        return 1;
      }
      auto id_res = iroh::base::EndpointId::from_str(peer_hex);
      if (id_res.is_err()) {
        std::fprintf(stderr, "Error: invalid --peer EndpointId: %s\n",
                     id_res.error().message.c_str());
        return 1;
      }
      auto gr_opt = ValidateAndNormalizeGoRules(go_rules_str, game_id, err);
      if (!gr_opt.has_value()) {
        std::fprintf(stderr, "Error: %s\n", err.c_str());
        return 1;
      }
      MatchInviteTicket t;
      t.game_id = std::string(shape->game_id);
      t.rows = shape->rows;
      t.cols = shape->cols;
      t.endpoint_id_hex = id_res.value().to_string();
      t.relay_url = rinfo.canonical_https_url;
      t.is_official_n0 = rinfo.is_official_n0;
      t.is_staging_n0 = rinfo.is_staging_n0;
      t.go_rules = *gr_opt;
      guest_ticket = std::move(t);
    }
    mode = BridgeCliMode::kHeadlessGuest;
  }

  auto shape_opt = LookupKnownGameShape(game_id);
  if (!shape_opt.has_value()) {
    std::fprintf(stderr, "Error: unsupported gameId '%s'\n", game_id.c_str());
    return 1;
  }

  std::string norm_go_rules;
  if (mode == BridgeCliMode::kHeadlessGuest && guest_ticket.has_value() &&
      go_rules_str.empty()) {
    norm_go_rules = guest_ticket->go_rules;
  } else {
    auto gr_opt = ValidateAndNormalizeGoRules(go_rules_str, game_id, err);
    if (!gr_opt.has_value()) {
      std::fprintf(stderr, "Error: %s\n", err.c_str());
      return 1;
    }
    norm_go_rules = *gr_opt;
  }

  if (protocol_str.empty()) {
    std::fprintf(
        stderr,
        "Error: --protocol <ndjson|uci|gtp|hex-gtp|tei|othello-gtp> is required\n");
    return 1;
  }
  auto proto_opt = ResolveProtocolFlag(protocol_str, game_id);
  if (!proto_opt.has_value()) {
    std::fprintf(stderr, "Error: unsupported --protocol '%s' for game '%s'\n",
                 protocol_str.c_str(), game_id.c_str());
    return 1;
  }

  std::vector<std::string> cmd_argv = SplitCommandString(cmd_str);
  for (auto& a : extra_args) {
    cmd_argv.push_back(std::move(a));
  }
  if (cmd_argv.empty()) {
    std::fprintf(stderr, "Error: --cmd \"<bot executable...>\" is required\n");
    return 1;
  }

  ClockConfig host_clock_cfg;
  if (mode == BridgeCliMode::kHeadlessHost) {
    auto clk_opt = ParseClockSpecString(clock_str, err);
    if (!clk_opt.has_value()) {
      std::fprintf(stderr, "Error: --clock: %s\n", err.c_str());
      return 1;
    }
    host_clock_cfg = *clk_opt;
  }

  iroh::io::NativeEventLoop loop;
  iroh::io::NativeHttpClient http(&loop);
  iroh::io::NativeWebSocketClient ws(&loop);
  http.set_block_private_ips(true);
  ws.set_block_private_ips(true);

  EngineConfig ecfg;
  ecfg.protocol = *proto_opt;
  ecfg.cmd_argv = cmd_argv;
  ecfg.game_id = std::string(shape_opt->game_id);
  ecfg.rows = shape_opt->rows;
  ecfg.cols = shape_opt->cols;
  ecfg.side = (mode == BridgeCliMode::kHeadlessHost) ? host_side : 1;
  ecfg.go_rules = norm_go_rules.empty() ? "chinese" : norm_go_rules;
  ecfg.move_timeout_ms = timeout_ms;
  ecfg.uci_options = uci_options;

  EngineWorker worker;
  if (!worker.Start(loop, ecfg, err)) {
    std::fprintf(stderr, "Failed to start local engine (%s): %s\n",
                 cmd_argv.front().c_str(), err.c_str());
    return 1;
  }
  if (!custom_name.empty()) {
    worker.SetEngineNameOverride(SanitizeDisplayName(custom_name, "External Bot"));
  }
  const std::string display_name = worker.engine_name();

  int exit_code = 0;
  std::function<void()> stop_active_runner;

  std::unique_ptr<LocalWsPairedRunner> local_ws_runner;
  std::shared_ptr<IrohPairedRunner> iroh_paired_runner;
  std::shared_ptr<HeadlessGuestRunner> guest_runner;
  std::shared_ptr<HeadlessHostRunner> host_runner;

  if (mode == BridgeCliMode::kPairLocalWs ||
      mode == BridgeCliMode::kListenLocalWs) {
    LocalWsPairedRunner::Options opts;
    opts.game_id = std::string(shape_opt->game_id);
    opts.go_rules = norm_go_rules;
    opts.print_pairing_info = true;
    if (mode == BridgeCliMode::kPairLocalWs) {
      opts.port = local_pair_tok->port;
      opts.token_hex = local_pair_tok->token_hex;
    } else {
      opts.port = static_cast<uint16_t>(listen_port);
      opts.token_hex = listen_token;
    }
    local_ws_runner =
        std::make_unique<LocalWsPairedRunner>(loop, worker, std::move(opts));
    if (!local_ws_runner->Start(err)) {
      std::fprintf(stderr, "Local WebSocket start failed: %s\n", err.c_str());
      worker.Stop();
      return 1;
    }
    stop_active_runner = [&]() {
      if (local_ws_runner) local_ws_runner->Stop();
      loop.stop();
    };
  } else if (mode == BridgeCliMode::kPairIroh) {
    IrohPairedRunner::Options opts;
    opts.token = *iroh_pair_tok;
    opts.default_go_rules = norm_go_rules;
    opts.auto_reconnect = true;
    opts.on_terminal = [&](bool ok, const std::string& reason) {
      if (!ok) {
        std::fprintf(stderr, "[bridge] iroh pairing terminated: %s\n",
                     reason.c_str());
        exit_code = 2;
      }
      loop.stop();
    };
    iroh_paired_runner = std::make_shared<IrohPairedRunner>(
        loop, http, ws, worker, std::move(opts));
    if (!iroh_paired_runner->Start(err)) {
      std::fprintf(stderr, "iroh pairing start failed: %s\n", err.c_str());
      worker.Stop();
      return 1;
    }
    stop_active_runner = [&]() {
      if (iroh_paired_runner) iroh_paired_runner->Stop();
      loop.stop();
    };
  } else if (mode == BridgeCliMode::kHeadlessGuest) {
    HeadlessGuestRunner::Options opts;
    opts.ticket = *guest_ticket;
    opts.bot_name = display_name;
    opts.auto_rematch = auto_rematch;
    opts.auto_reconnect = true;
    opts.on_stopped = [&](bool ok, const std::string& reason) {
      if (!ok) {
        std::fprintf(stderr, "[bridge-guest] stopped with error: %s\n",
                     reason.c_str());
        exit_code = 2;
      }
      loop.stop();
    };
    guest_runner = std::make_shared<HeadlessGuestRunner>(
        loop, http, ws, worker, std::move(opts));
    if (!guest_runner->Start(err)) {
      std::fprintf(stderr, "Headless Guest start failed: %s\n", err.c_str());
      worker.Stop();
      return 1;
    }
    stop_active_runner = [&]() {
      if (guest_runner) guest_runner->Stop(true, "sigint");
      loop.stop();
    };
  } else if (mode == BridgeCliMode::kHeadlessHost) {
    HeadlessHostRunner::Options opts;
    opts.game_id = std::string(shape_opt->game_id);
    opts.host_seat = host_side;
    opts.host_name = display_name;
    opts.clock_cfg = host_clock_cfg;
    opts.go_rules = norm_go_rules;
    opts.policy = policy_str;
    opts.relay_spec = relay_arg.empty() ? "auto" : relay_arg;
    opts.enable_pkarr = enable_pkarr;
    opts.allow_spectators = allow_spectators;
    opts.max_spectators = max_spectators;
    opts.allow_ai_seats = allow_ai_seats;
    opts.wait_start = wait_start;
    opts.auto_rematch = auto_rematch;
    opts.exit_on_match_end = exit_after_match;
    opts.print_ticket = true;
    opts.on_stopped = [&]() { loop.stop(); };
    host_runner = std::make_shared<HeadlessHostRunner>(
        loop, http, ws, worker, std::move(opts));
    if (!host_runner->Start(err)) {
      std::fprintf(stderr, "Headless Host start failed: %s\n", err.c_str());
      worker.Stop();
      return 1;
    }
    stop_active_runner = [&]() {
      if (host_runner) host_runner->Stop(/*notify_closed=*/true);
      loop.stop();
    };
  }

  // Async-signal-safe Ctrl+C / SIGTERM poller on the cooperative event loop.
  std::function<void()> arm_signal_watch;
  arm_signal_watch = [&]() {
    loop.schedule_after(100, [&]() {
      if (g_stop_requested.load(std::memory_order_relaxed)) {
        if (stop_active_runner) stop_active_runner();
        return;
      }
      arm_signal_watch();
    });
  };
  arm_signal_watch();

  loop.run();

  if (local_ws_runner) local_ws_runner->Stop();
  if (iroh_paired_runner) iroh_paired_runner->Stop();
  if (guest_runner) guest_runner->Stop(true, "exit");
  if (host_runner) host_runner->Stop(false);
  worker.Stop();
  return exit_code;
}
