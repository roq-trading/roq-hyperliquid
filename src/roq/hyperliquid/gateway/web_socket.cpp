/* Copyright (c) 2017-2026, Hans Erik Thrane */

#include "roq/hyperliquid/gateway/web_socket.hpp"

#include "roq/logging.hpp"

#include "roq/mask.hpp"

#include "roq/utils/safe_cast.hpp"

#include "roq/utils/exceptions/unhandled.hpp"

#include "roq/utils/charconv/to_string.hpp"

#include "roq/utils/metrics/factory.hpp"

#include "roq/server/oms/exceptions.hpp"

#include "roq/hyperliquid/tools/encoder.hpp"

#include "roq/hyperliquid/protocol/json/map.hpp"
#include "roq/hyperliquid/protocol/json/utils.hpp"

using namespace std::literals;

namespace roq {
namespace hyperliquid {
namespace gateway {

// === CONSTANTS ===

namespace {
auto const NAME = "ex"sv;

auto const SUPPORTS = Mask{
    SupportType::ORDER_ACK,
    SupportType::BATCH_ORDER,
    SupportType::CREATE_ORDER,
    SupportType::MODIFY_ORDER,
    SupportType::CANCEL_ORDER,
};

size_t const MAX_DECODE_BUFFER_DEPTH = 2;

uint64_t const REQUEST_ID = 1'000'000;
}  // namespace

// === HELPERS ===

namespace {
auto create_name(auto stream_id) {
  return fmt::format("{}:{}"sv, stream_id, NAME);
}

auto create_connection(auto &handler, auto &settings, auto &context, auto &shared) {
  auto config = web::socket::Client::Config{
      // connection
      .interface = {},
      .uris = {&settings.ws.uri, 1},
      .host = settings.ws.host,
      .validate_certificate = settings.net.tls_validate_certificate,
      // connection manager
      .connection_timeout = settings.net.connection_timeout,
      .disconnect_on_idle_timeout = settings.net.disconnect_on_idle_timeout,
      .always_reconnect = true,
      // proxy
      .proxy = {},
      // http
      .user_agent = ROQ_PACKAGE_NAME,
      .request_timeout = {},
      .ping_frequency = settings.ws.ping_freq,
      // implementation
      .decode_buffer_size = settings.misc.decode_buffer_size,
      .encode_buffer_size = settings.misc.encode_buffer_size,
  };
  return web::socket::Client::create(handler, context, config, shared.throttle, []() { return std::string(); });
}

struct create_metrics final : public utils::metrics::Factory {
  create_metrics(auto &settings, auto &group, auto const &function) : utils::metrics::Factory{settings.app.name, group, function} {}
};

auto get_exchange_from_coin(auto &coin, auto &settings) {
  if (settings.aggregator) {
    auto sep = coin.find_first_of(':');
    if (sep == std::string_view::npos) {
      return settings.exchange;
    }
    return coin.substr(0, sep);
  } else {
    return settings.exchange;
  }
}

auto encode_request_id(RequestType request_type, uint8_t user_id, uint64_t order_or_batch_id) {
  assert(request_type != RequestType{});
  assert(user_id != SOURCE_SELF);
  assert(order_or_batch_id <= ORDER_ID_MAX);
  return (static_cast<uint64_t>(static_cast<uint8_t>(request_type)) << 56) | (static_cast<uint64_t>(user_id) << 48) | order_or_batch_id;
}

auto decode_request_id(uint64_t request_id) {
  auto request_type = static_cast<RequestType>(request_id >> 56);
  auto user_id = static_cast<uint8_t>(request_id >> 48);
  auto order_or_batch_id = request_id & ORDER_ID_MAX;
  return std::tuple{request_type, user_id, order_or_batch_id};
}
}  // namespace

// === IMPLEMENTATION ===

WebSocket::WebSocket(Handler &handler, io::Context &context, uint16_t stream_id, Account &account, Shared &shared)
    : server::OrderActionStream{stream_id, account.name, SUPPORTS}, handler_{handler}, name_{create_name(stream_id)},
      ping_frequency_{shared.settings.ws.ping_freq}, connection_{create_connection(*this, shared.settings, context, shared)},
      decode_buffer_{shared.settings.misc.decode_buffer_size, MAX_DECODE_BUFFER_DEPTH},
      counter_{
          .disconnect = create_metrics(shared.settings, name_, "disconnect"sv),
      },
      profile_{
          .parse = create_metrics(shared.settings, name_, "parse"sv),
          .pong = create_metrics(shared.settings, name_, "pong"sv),
          .error = create_metrics(shared.settings, name_, "error"sv),
          .subscription_response = create_metrics(shared.settings, name_, "subscription_response"sv),
          .user = create_metrics(shared.settings, name_, "user"sv),
          .user_fundings = create_metrics(shared.settings, name_, "user_fundings"sv),
          .user_fills = create_metrics(shared.settings, name_, "user_fills"sv),
          .order_updates = create_metrics(shared.settings, name_, "order_updates"sv),
      },
      latency_{
          .ping = create_metrics(shared.settings, name_, "ping"sv),
          .heartbeat = create_metrics(shared.settings, name_, "heartbeat"sv),
      },
      account_{account}, shared_{shared}, batch_id_{stream_id * REQUEST_ID} {
}

// server::Stream

void WebSocket::operator()(metrics::Writer &writer) const {
  writer
      // counter
      .write(counter_.disconnect, metrics::Type::COUNTER)
      // profile
      .write(profile_.parse, metrics::Type::PROFILE)
      .write(profile_.pong, metrics::Type::PROFILE)
      .write(profile_.error, metrics::Type::PROFILE)
      .write(profile_.subscription_response, metrics::Type::PROFILE)
      .write(profile_.user, metrics::Type::PROFILE)
      .write(profile_.user_fundings, metrics::Type::PROFILE)
      .write(profile_.user_fills, metrics::Type::PROFILE)
      .write(profile_.order_updates, metrics::Type::PROFILE)
      // latency
      .write(latency_.ping, metrics::Type::LATENCY)
      .write(latency_.heartbeat, metrics::Type::LATENCY);
}

void WebSocket::operator()(Trace<Start> const &event) {
  (*connection_)(event);
}

void WebSocket::operator()(Trace<Stop> const &event) {
  (*connection_)(event);
}

void WebSocket::operator()(Trace<Timer> const &event) {
  auto &[trace_info, timer] = event;
  if ((*connection_)(event)) {
    if (ready()) {
      if (next_ping_ < trace_info.origin_create_time) {
        assert(ping_frequency_.count() > 0);
        next_ping_ = trace_info.origin_create_time + ping_frequency_ / 2;
        send_ping();
      }
    }
  }
}

void WebSocket::operator()(Trace<ConnectionStatus> const &event, std::string_view const &reason) {
  auto &[trace_info, connection_status] = event;
  if (update(connection_status, reason)) {
    auto stream_status = StreamStatus{
        .stream_id = stream_id,
        .account = account,
        .supports = supports,
        .transport = Transport::TCP,
        .protocol = Protocol::WS,
        .encoding = {Encoding::JSON},
        .priority = Priority::PRIMARY,
        .connection_status = connection_status,
        .reason = reason,
        .interface = (*connection_).get_interface(),
        .proxy = (*connection_).get_proxy(),
        .peer = (*connection_).get_current_peer(),
        .authority = (*connection_).get_current_authority(),
        .path = (*connection_).get_current_path(),
    };
    log::info("stream_status={}"sv, stream_status);
    create_trace_and_dispatch(shared_.dispatcher, trace_info, stream_status);
  }
}

// server::OrderActionStream

void WebSocket::operator()(Trace<server::oms::Batch> const &event) {
  auto &[trace_info, batch] = event;
  auto now_utc = std::chrono::duration_cast<std::chrono::milliseconds>(trace_info.origin_create_time_utc);
  auto expires_after_utc = now_utc + shared_.settings.rest.recv_window;
  std::vector<uint64_t> order_ids;
  auto [action, packed] = tools::Encoder::create_batch(batch, now_utc, expires_after_utc, order_ids);
  auto request = account_.sign_l1_action(action, packed, now_utc, expires_after_utc);
  auto batch_id = ++batch_id_;
  auto id = encode_request_id(RequestType::UNDEFINED, batch.user_id, batch_id);
  auto message = fmt::format(
      R"({{)"
      R"("method":"post",)"
      R"("id":{},)"
      R"("request":{{)"
      R"("type":"action",)"
      R"("payload":{})"
      R"(}})"
      R"(}})"sv,
      id,
      request);
  log::warn(R"(DEBUG message="{}")"sv, message);
  (*connection_).send_text(message);
  log::warn("DEBUG adding stream_id={}, batch_id={}, user_id={}"sv, stream_id, batch_id, batch.user_id);
  batch_orders_.emplace_back(std::make_pair(batch.user_id, std::move(order_ids)));
}

void WebSocket::operator()(
    Trace<CreateOrder> const &event, server::oms::Order const &order, server::oms::RefData const &ref_data, std::string_view const &request_id) {
  auto &[trace_info, create_order] = event;
  auto now_utc = std::chrono::duration_cast<std::chrono::milliseconds>(trace_info.origin_create_time_utc);
  auto expires_after_utc = now_utc + shared_.settings.rest.recv_window;
  auto [action, packed] = tools::Encoder::create_order(create_order, order, ref_data, request_id, now_utc, expires_after_utc);
  auto request = account_.sign_l1_action(action, packed, now_utc, expires_after_utc);
  auto id = encode_request_id(RequestType::CREATE_ORDER, order.user_id, order.order_id);
  auto message = fmt::format(
      R"({{)"
      R"("method":"post",)"
      R"("id":{},)"
      R"("request":{{)"
      R"("type":"action",)"
      R"("payload":{})"
      R"(}})"
      R"(}})"sv,
      id,
      request);
  log::warn(R"(DEBUG message="{}")"sv, message);
  (*connection_).send_text(message);
}

void WebSocket::operator()(
    Trace<ModifyOrder> const &event,
    server::oms::Order const &order,
    server::oms::RefData const &ref_data,
    std::string_view const &request_id,
    std::string_view const &previous_request_id) {
  auto &[trace_info, modify_order] = event;
  auto now_utc = std::chrono::duration_cast<std::chrono::milliseconds>(trace_info.origin_create_time_utc);
  auto expires_after_utc = now_utc + shared_.settings.rest.recv_window;
  auto [action, packed] = tools::Encoder::modify_order(modify_order, order, ref_data, request_id, previous_request_id, now_utc, expires_after_utc);
  auto request = account_.sign_l1_action(action, packed, now_utc, expires_after_utc);
  auto id = encode_request_id(RequestType::MODIFY_ORDER, order.user_id, order.order_id);
  auto message = fmt::format(
      R"({{)"
      R"("method":"post",)"
      R"("id":{},)"
      R"("request":{{)"
      R"("type":"action",)"
      R"("payload":{})"
      R"(}})"
      R"(}})"sv,
      id,
      request);
  log::warn(R"(DEBUG message="{}")"sv, message);
  (*connection_).send_text(message);
}

void WebSocket::operator()(
    Trace<CancelOrder> const &event,
    server::oms::Order const &order,
    server::oms::RefData const &ref_data,
    std::string_view const &request_id,
    std::string_view const &previous_request_id) {
  auto &[trace_info, cancel_order] = event;
  auto now_utc = std::chrono::duration_cast<std::chrono::milliseconds>(trace_info.origin_create_time_utc);
  auto expires_after_utc = now_utc + shared_.settings.rest.recv_window;
  auto [action, packed] = tools::Encoder::cancel_order(cancel_order, order, ref_data, request_id, previous_request_id, now_utc, expires_after_utc);
  auto request = account_.sign_l1_action(action, packed, now_utc, expires_after_utc);
  auto id = encode_request_id(RequestType::CANCEL_ORDER, order.user_id, order.order_id);
  auto message = fmt::format(
      R"({{)"
      R"("method":"post",)"
      R"("id":{},)"
      R"("request":{{)"
      R"("type":"action",)"
      R"("payload":{})"
      R"(}})"
      R"(}})"sv,
      id,
      request);
  log::warn(R"(DEBUG message="{}")"sv, message);
  (*connection_).send_text(message);
}

void WebSocket::operator()(Trace<CancelAllOrders> const &, [[maybe_unused]] std::string_view const &request_id) {
  throw server::oms::NotSupported{"not supported"sv};
}

// web::socket::Client::Handler

void WebSocket::operator()(Trace<web::socket::Connected> const &) {
}

void WebSocket::operator()(Trace<web::socket::Disconnected> const &event) {
  auto &[trace_info, disconnected] = event;
  ++counter_.disconnect;
  publish(trace_info, ConnectionStatus::DISCONNECTED);
  batch_orders_.clear();
}

void WebSocket::operator()(Trace<web::socket::Ready> const &event) {
  auto &[trace_info, ready] = event;
  publish(trace_info, ConnectionStatus::READY);
}

void WebSocket::operator()(Trace<web::socket::Close> const &event) {
  auto &[trace_info, close] = event;
  log::warn("close={}"sv, close);
}

void WebSocket::operator()(Trace<web::socket::Latency> const &event) {
  auto &[trace_info, latency] = event;
  auto external_latency = ExternalLatency{
      .stream_id = stream_id,
      .account = account,
      .latency = latency.sample,
  };
  create_trace_and_dispatch(shared_.dispatcher, trace_info, external_latency);
  latency_.ping.update(latency.sample);
}

void WebSocket::operator()(Trace<web::socket::Text> const &event) {
  auto &[trace_info, text] = event;
  parse(trace_info, text.payload);
}

void WebSocket::operator()(Trace<web::socket::Binary> const &) {
  log::fatal("Unexpected"sv);
}

// protocol::json::Parser::Handler

void WebSocket::operator()(Trace<protocol::json::Pong> const &event) {
  profile_.pong([&]() {
    auto &[trace_info, pong] = event;
    log::info<5>("pong={}"sv, pong);
    (*connection_).touch(trace_info.source_receive_time);
  });
}

void WebSocket::operator()(Trace<protocol::json::Error> const &event) {
  profile_.error([&]() {
    auto &[trace_info, error] = event;
    log::error("error={}"sv, error);
    (*connection_).touch(trace_info.source_receive_time);
  });
}

void WebSocket::operator()(Trace<protocol::json::SubscriptionResponse> const &) {
  log::fatal("Unexpected"sv);
}

void WebSocket::operator()(Trace<protocol::json::BBO> const &) {
  log::fatal("Unexpected"sv);
}

void WebSocket::operator()(Trace<protocol::json::L2Book> const &) {
  log::fatal("Unexpected"sv);
}

void WebSocket::operator()(Trace<protocol::json::Trades> const &) {
  log::fatal("Unexpected"sv);
}

void WebSocket::operator()(Trace<protocol::json::ActiveAssetCtx> const &) {
  log::fatal("Unexpected"sv);
}

void WebSocket::operator()(Trace<protocol::json::SpotMeta> const &) {
  log::fatal("Unexpected"sv);
}

void WebSocket::operator()(Trace<protocol::json::User> const &event) {
  profile_.user([&]() {
    auto &[trace_info, user] = event;
    log::info<2>("user={}"sv, user);
    // XXX FIXME TODO funding
    // XXX FIXME TODO fills
  });
}

void WebSocket::operator()(Trace<protocol::json::UserFundings> const &event) {
  profile_.user_fundings([&]() {
    auto &[trace_info, user_fundings] = event;
    log::info<2>("user_fundings={}"sv, user_fundings);
  });
}

void WebSocket::operator()(Trace<protocol::json::UserFills> const &event) {
  profile_.user_fills([&]() {
    auto &[trace_info, user_fills] = event;
    log::info<2>("user_fills={}"sv, user_fills);
  });
}

void WebSocket::operator()(Trace<protocol::json::OrderUpdates> const &event) {
  profile_.order_updates([&]() {
    auto &[trace_info, order_updates] = event;
    log::info<2>("order_updates={}"sv, order_updates);
    for (auto &item : order_updates.data) {
      // log::warn("DEBUG item={}"sv, item);
      auto exchange = get_exchange_from_coin(item.order.coin, shared_.settings);
      auto external_order_id = fmt::format("{}"sv, item.order.oid);
      auto client_order_id = protocol::json::get_client_order_id(item.order.cloid);
      auto order_status = map(item.status).get<OrderStatus>();
      auto error = [&]() -> Error {
        if (order_status == OrderStatus::REJECTED) {
          return Error::UNKNOWN;
        }
        return {};
      }();
      auto text = [&]() -> std::string_view {
        if (order_status == OrderStatus::REJECTED) {
          return item.status.as_raw_text();
        }
        return {};
      }();
      auto traded_quantity = item.order.orig_sz - item.order.sz;
      auto order_update = server::oms::OrderUpdate{
          .account = account_.name,
          .exchange = exchange,
          .symbol = item.order.coin,
          .side = map(item.order.side),
          .position_effect = {},
          .margin_mode = {},
          .max_show_quantity = NaN,
          .order_type = OrderType::LIMIT,     // note!
          .time_in_force = TimeInForce::GTC,  // note! we need this to always be GTC due to modify order using it
          .execution_instructions = {},
          .execution_destination = {},
          .create_time_utc = item.order.timestamp,
          .update_time_utc = item.status_timestamp,
          .external_trace_id = {},
          .external_account = {},
          .external_order_id = external_order_id,
          .client_order_id = client_order_id,
          .order_status = order_status,
          .error = error,
          .text = text,
          .quantity = item.order.orig_sz,
          .price = item.order.limit_px,
          .stop_price = NaN,
          .leverage = NaN,
          .remaining_quantity = item.order.sz,
          .traded_quantity = traded_quantity,
          .average_traded_price = NaN,
          .last_traded_quantity = {},
          .last_traded_price = {},
          .last_liquidity = {},
          .routing_id = {},
          .max_request_version = {},
          .max_response_version = {},
          .max_accepted_version = {},
          .update_type = UpdateType::INCREMENTAL,
          .sending_time_utc = {},
      };
      log::warn("DEBUG order_update={}"sv, order_update);
      create_trace_and_dispatch(shared_.dispatcher, trace_info, order_update, stream_id);
    }
  });
}

void WebSocket::operator()(Trace<protocol::json::Notification> const &event) {
  auto &[trace_info, notification] = event;
  log::warn("notification={}"sv, notification);
}

void WebSocket::operator()(Trace<protocol::json::ActionError> const &event) {
  auto &[trace_info, action_error] = event;
  log::warn("DEBUG action_error={}"sv, action_error);
  auto [request_type, user_id, order_or_batch_id] = decode_request_id(action_error.data.id);
  log::warn("DEBUG request_type={}, user_id={}, order_or_batch_id={}"sv, request_type, user_id, order_or_batch_id);
  auto callback = [&]([[maybe_unused]] size_t index, auto order_id) {
    auto handle_error = [&](auto origin, auto status, auto error, auto const &text) {
      log::warn(R"(origin={}, error={}, status={}, text="{}")"sv, origin, error, status, text);
      auto response = server::oms::Response{
          .request_type = request_type,
          .origin = origin,
          .request_status = status,
          .error = error,
          .text = text,
          .version = {},
          .request_id = {},
          .external_trace_id = {},
          .external_order_id = {},
          .client_order_id = {},
          .quantity = NaN,
          .price = NaN,
      };
      create_trace_and_dispatch(shared_.dispatcher, trace_info, response, stream_id, user_id, order_or_batch_id);
    };
    auto helper = [&]([[maybe_unused]] auto &order) {
      handle_error(Origin::EXCHANGE, RequestStatus::REJECTED, Error::UNKNOWN, action_error.data.response.payload.response);
    };
    if (shared_.dispatcher.find_order(user_id, order_id, helper)) {
    } else {
      log::warn("Unexpected: user_id={}, order_id={}"sv, user_id, order_id);
    }
  };
  switch (request_type) {
    using enum RequestType;
    case UNDEFINED:
      dispatch_batch(user_id, order_or_batch_id, callback);
      break;
    case CREATE_ORDER:
    case MODIFY_ORDER:
    case CANCEL_ORDER:
      callback(0, order_or_batch_id);
      break;
  }
}

void WebSocket::operator()(Trace<protocol::json::ActionOrder> const &event) {
  auto &[trace_info, action_order] = event;
  log::warn("DEBUG action_order={}"sv, action_order);
  auto [request_type, user_id, order_or_batch_id] = decode_request_id(action_order.data.id);
  log::warn("DEBUG request_type={}, user_id={}, order_or_batch_id={}"sv, request_type, user_id, order_or_batch_id);
  auto callback = [&](size_t index, auto order_id) {
    auto handle_error = [&](auto origin, auto status, auto error, auto &text) {
      log::warn(R"(origin={}, error={}, status={}, text="{}")"sv, origin, error, status, text);
      auto response = server::oms::Response{
          .request_type = RequestType::CREATE_ORDER,
          .origin = origin,
          .request_status = status,
          .error = error,
          .text = text,
          .version = 1,
          .request_id = {},
          .external_trace_id = {},
          .external_order_id = {},
          .client_order_id = {},
          .quantity = NaN,
          .price = NaN,
      };
      create_trace_and_dispatch(shared_.dispatcher, trace_info, response, stream_id, user_id, order_id);
    };
    auto message = [&]() -> std::string_view {
      if (std::size(action_order.data.response.payload.response.data.statuses) <= index) {
        return {};
      }
      auto &status = action_order.data.response.payload.response.data.statuses[index];
      if (!std::empty(status.filled.cloid)) {  // we don't need to do anything if exchange has assigned a client order id
        return {};
      }
      return status.error;
    }();
    if (!std::empty(message)) {
      auto helper = [&]([[maybe_unused]] auto &order) { handle_error(Origin::EXCHANGE, RequestStatus::REJECTED, Error::UNKNOWN, message); };
      if (shared_.dispatcher.find_order(user_id, order_id, helper)) {
      } else {
        log::warn("Unexpected: user_id={}, order_id={}"sv, user_id, order_id);
      }
    }
  };
  switch (request_type) {
    using enum RequestType;
    case UNDEFINED:
      dispatch_batch(user_id, order_or_batch_id, callback);
      break;
    case CREATE_ORDER:
      callback(0, order_or_batch_id);
      break;
    case MODIFY_ORDER:
    case CANCEL_ORDER:
      log::fatal("Unexpected: request_type={}"sv, request_type);
  }
}

void WebSocket::operator()(Trace<protocol::json::ActionCancel> const &event) {
  auto &[trace_info, action_cancel] = event;
  log::warn("DEBUG action_cancel={}"sv, action_cancel);
  // check success / failure
  std::string_view statuses = action_cancel.data.response.payload.response.data.statuses;
  // note! we can't parse the response because they use different types for success and failure
  log::warn(R"(DEBUG statuses="{}")"sv, statuses);
  if (std::empty(statuses) || statuses == R"(["success"])") {
    return;
  }
  // XXX FIXME TODO parse statuses => message
  auto message = statuses;
  auto [request_type, user_id, order_or_batch_id] = decode_request_id(action_cancel.data.id);
  log::warn("DEBUG request_type={}, user_id={}, order_or_batch_id={}"sv, request_type, user_id, order_or_batch_id);
  if (request_type != RequestType::CANCEL_ORDER) {
    log::fatal("Unexpected: request_type={}"sv, request_type);
  }
  auto handle_error = [&](auto origin, auto status, auto error, auto const &text) {
    log::warn(R"(origin={}, error={}, status={}, text="{}")"sv, origin, error, status, text);
    auto response = server::oms::Response{
        .request_type = request_type,
        .origin = origin,
        .request_status = status,
        .error = error,
        .text = text,
        .version = {},  // note! using heuristics
        .request_id = {},
        .external_trace_id = {},
        .external_order_id = {},
        .client_order_id = {},
        .quantity = NaN,
        .price = NaN,
    };
    create_trace_and_dispatch(shared_.dispatcher, trace_info, response, stream_id, user_id, order_or_batch_id);
  };
  auto helper = [&]([[maybe_unused]] auto &order) { handle_error(Origin::EXCHANGE, RequestStatus::REJECTED, Error::UNKNOWN, message); };
  if (shared_.dispatcher.find_order(user_id, order_or_batch_id, helper)) {
  } else {
    log::warn("Unexpected: user_id={}, order_id={}"sv, user_id, order_or_batch_id);
  }
}

// helpers

void WebSocket::send_ping() {
  auto message = R"({"method":"ping"})";
  (*connection_).send_text(message);
}

template <typename Callback>
void WebSocket::dispatch_batch(uint8_t user_id, uint32_t batch_id, Callback callback) {
  if (std::empty(batch_orders_)) {
    log::warn("Unexpected"sv);
  } else {
    auto &[user_id_2, order_ids] = batch_orders_.front();
    if (user_id != user_id_2) {  // broken chain?
      log::fatal("Unexpected: user_id={}/{}, order_ids=[{}]"sv, user_id, user_id_2, order_ids);
    }
    for (size_t i = 0; i < std::size(order_ids); ++i) {
      callback(i, order_ids[i]);
    }
    log::warn("DEBUG removing stream_id={}, batch_id={}, user_id={}"sv, stream_id, batch_id, user_id);
    batch_orders_.pop_front();
  }
}

void WebSocket::parse(TraceInfo const &trace_info, std::string_view const &message) {
  profile_.parse([&]() {
    auto log_message = [&]() { log::warn(R"(*** PLEASE REPORT *** message="{}")"sv, message); };
    try {
      if (!protocol::json::Parser::dispatch(*this, message, decode_buffer_, trace_info, shared_.settings.app.disable_strict_parsing)) {
        log_message();
      }
    } catch (...) {
      log_message();
      utils::exceptions::Unhandled::terminate();
    }
  });
}

}  // namespace gateway
}  // namespace hyperliquid
}  // namespace roq
