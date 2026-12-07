#include <amqp.h>
#include <amqp_tcp_socket.h>
#include <httplib.h>
#include <nlohmann/json.hpp>
#include <pqxx/pqxx>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <memory>
#include <random>
#include <sstream>
#include <string>
#include <thread>

using json = nlohmann::json;

std::atomic<uint64_t> messages_processed{0};
std::atomic<uint64_t> db_errors{0};

std::string get_env(const char* name, const char* fallback) {
    const char* val = std::getenv(name);
    return val ? std::string(val) : std::string(fallback);
}

uint64_t now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

std::string random_hex(size_t num_bytes) {
    static thread_local std::mt19937 rng(std::random_device{}());
    std::uniform_int_distribution<int> dist(0, 255);
    std::ostringstream oss;
    oss << std::hex << std::setfill('0');
    for (size_t i = 0; i < num_bytes; ++i) {
        oss << std::setw(2) << dist(rng);
    }
    return oss.str();
}

void send_span(const std::string& tempo_host, const std::string& trace_id,
               const std::string& span_id, const std::string& parent_span_id,
               const std::string& name, uint64_t start_ns, uint64_t end_ns,
               const std::string& action, bool ok) {
    json span = {
        {"traceId", trace_id},
        {"spanId", span_id},
        {"name", name},
        {"kind", 4}, // SPAN_KIND_CONSUMER
        {"startTimeUnixNano", std::to_string(start_ns)},
        {"endTimeUnixNano", std::to_string(end_ns)},
        {"attributes", {
            {{"key", "db.system"}, {"value", {{"stringValue", "postgresql"}}}},
            {{"key", "order.action"}, {"value", {{"stringValue", action}}}}
        }},
        {"status", {{"code", ok ? 1 : 2}}}
    };
    if (!parent_span_id.empty()) {
        span["parentSpanId"] = parent_span_id;
    }

    json otlp = {
        {"resourceSpans", {{
            {"resource", {
                {"attributes", {{{"key", "service.name"}, {"value", {{"stringValue", "consumer"}}}}}}
            }},
            {"scopeSpans", {{
                {"scope", {{"name", "cpp-tracer"}}},
                {"spans", {span}}
            }}}
        }}}
    };

    httplib::Client cli(tempo_host, 4318);
    cli.set_connection_timeout(1);
    cli.Post("/v1/traces", otlp.dump(), "application/json");
}

void start_metrics_server(int port) {
    httplib::Server svr;
    svr.Get("/metrics", [](const httplib::Request&, httplib::Response& res) {
        std::string body =
            "# HELP consumer_messages_processed_total Total messages processed and saved to DB\n"
            "# TYPE consumer_messages_processed_total counter\n"
            "consumer_messages_processed_total " + std::to_string(messages_processed.load()) + "\n"
            "# HELP consumer_db_errors_total Total database operation errors\n"
            "# TYPE consumer_db_errors_total counter\n"
            "consumer_db_errors_total " + std::to_string(db_errors.load()) + "\n";
        res.set_content(body, "text/plain; version=0.0.4");
    });
    svr.listen("0.0.0.0", port);
}

std::unique_ptr<pqxx::connection> connect_postgres(const std::string& conn_str) {
    while (true) {
        try {
            auto conn = std::make_unique<pqxx::connection>(conn_str);
            if (conn->is_open()) {
                std::cout << json{{"level", "info"}, {"service", "consumer"},
                                  {"msg", "Connected to PostgreSQL"}}.dump() << std::endl;
                return conn;
            }
        } catch (const std::exception& e) {
            std::cerr << json{{"level", "warn"}, {"service", "consumer"},
                              {"msg", "PostgreSQL unavailable, retrying in 3s"},
                              {"error", e.what()}}.dump() << std::endl;
        }
        std::this_thread::sleep_for(std::chrono::seconds(3));
    }
}

amqp_connection_state_t connect_rabbitmq(const std::string& host, int port,
                                         const std::string& user, const std::string& pass) {
    while (true) {
        amqp_connection_state_t conn = amqp_new_connection();
        amqp_socket_t* socket = amqp_tcp_socket_new(conn);
        if (socket && amqp_socket_open(socket, host.c_str(), port) == AMQP_STATUS_OK) {
            auto login = amqp_login(conn, "/", 0, 131072, 0, AMQP_SASL_METHOD_PLAIN,
                                    user.c_str(), pass.c_str());
            if (login.reply_type == AMQP_RESPONSE_NORMAL) {
                amqp_channel_open(conn, 1);
                amqp_queue_declare(conn, 1, amqp_cstring_bytes("orders_queue"),
                                   0, 1, 0, 0, amqp_empty_table);
                amqp_basic_consume(conn, 1, amqp_cstring_bytes("orders_queue"),
                                   amqp_empty_bytes, 0, 0, 0, amqp_empty_table);
                if (amqp_get_rpc_reply(conn).reply_type == AMQP_RESPONSE_NORMAL) {
                    std::cout << json{{"level", "info"}, {"service", "consumer"},
                                      {"msg", "Connected to RabbitMQ"}}.dump() << std::endl;
                    return conn;
                }
            }
        }
        amqp_destroy_connection(conn);
        std::cerr << json{{"level", "warn"}, {"service", "consumer"},
                          {"msg", "RabbitMQ unavailable, retrying in 3s"}}.dump() << std::endl;
        std::this_thread::sleep_for(std::chrono::seconds(3));
    }
}

int main() {
    std::string rmq_host = get_env("RABBITMQ_HOST", "rabbitmq");
    int rmq_port = std::stoi(get_env("RABBITMQ_PORT", "5672"));
    std::string rmq_user = get_env("RABBITMQ_USER", "guest");
    std::string rmq_pass = get_env("RABBITMQ_PASS", "guest");
    std::string pg_conn_str = get_env("DATABASE_URL",
                                      "postgresql://admin:secret@postgres:5432/app_db");
    std::string tempo_host = get_env("TEMPO_HOST", "tempo");

    std::thread metrics_thread(start_metrics_server, 8002);
    metrics_thread.detach();

    auto db = connect_postgres(pg_conn_str);
    amqp_connection_state_t rmq = connect_rabbitmq(rmq_host, rmq_port, rmq_user, rmq_pass);

    while (true) {
        amqp_envelope_t envelope;
        amqp_maybe_release_buffers(rmq);
        amqp_rpc_reply_t res = amqp_consume_message(rmq, &envelope, nullptr, 0);

        if (res.reply_type != AMQP_RESPONSE_NORMAL) {
            std::cerr << json{{"level", "error"}, {"service", "consumer"},
                              {"msg", "RabbitMQ consume error, reconnecting"}}.dump() << std::endl;
            amqp_destroy_connection(rmq);
            rmq = connect_rabbitmq(rmq_host, rmq_port, rmq_user, rmq_pass);
            continue;
        }

        std::string raw(static_cast<char*>(envelope.message.body.bytes),
                        envelope.message.body.len);

        uint64_t start = now_ns();
        std::string trace_id = random_hex(16);
        std::string parent_span_id;
        std::string span_id = random_hex(8);
        std::string action = "unknown";

        try {
            json payload = json::parse(raw);
            action = payload.at("action").get<std::string>();
            if (payload.contains("trace_id")) trace_id = payload["trace_id"].get<std::string>();
            if (payload.contains("parent_span_id")) parent_span_id = payload["parent_span_id"].get<std::string>();

            pqxx::work txn(*db);
            if (action == "create") {
                txn.exec_params(
                    "INSERT INTO orders (customer_name, amount, status) VALUES ($1, $2, 'new')",
                    payload.at("customer_name").get<std::string>(),
                    payload.at("amount").get<double>());
            } else if (action == "update") {
                txn.exec_params(
                    "UPDATE orders SET status = $1, updated_at = CURRENT_TIMESTAMP "
                    "WHERE id = (SELECT id FROM orders ORDER BY RANDOM() LIMIT 1)",
                    payload.at("status").get<std::string>());
            }
            txn.commit();
            uint64_t end = now_ns();

            messages_processed++;
            send_span(tempo_host, trace_id, span_id, parent_span_id,
                      "process_order_db", start, end, action, true);
            std::cout << json{{"level", "info"}, {"service", "consumer"},
                              {"trace_id", trace_id}, {"msg", "Processed event"},
                              {"action", action}}.dump() << std::endl;
        } catch (const std::exception& e) {
            uint64_t end = now_ns();
            db_errors++;
            send_span(tempo_host, trace_id, span_id, parent_span_id,
                      "process_order_db", start, end, action, false);
            std::cerr << json{{"level", "error"}, {"service", "consumer"},
                              {"trace_id", trace_id}, {"msg", "Failed to process event"},
                              {"error", e.what()}}.dump() << std::endl;
            if (!db->is_open()) {
                db = connect_postgres(pg_conn_str);
            }
        }

        amqp_basic_ack(rmq, 1, envelope.delivery_tag, 0);
        amqp_destroy_envelope(&envelope);
    }
}