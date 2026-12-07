#include <amqp.h>
#include <amqp_tcp_socket.h>
#include <httplib.h>
#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <random>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

using json = nlohmann::json;

std::atomic<uint64_t> messages_sent{0};
std::atomic<uint64_t> publish_errors{0};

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
               const std::string& span_id, const std::string& name,
               uint64_t start_ns, uint64_t end_ns, const std::string& action) {
    json otlp = {
        {"resourceSpans", {{
            {"resource", {
                {"attributes", {{{"key", "service.name"}, {"value", {{"stringValue", "producer"}}}}}}
            }},
            {"scopeSpans", {{
                {"scope", {{"name", "cpp-tracer"}}},
                {"spans", {{
                    {"traceId", trace_id},
                    {"spanId", span_id},
                    {"name", name},
                    {"kind", 3}, // SPAN_KIND_PRODUCER
                    {"startTimeUnixNano", std::to_string(start_ns)},
                    {"endTimeUnixNano", std::to_string(end_ns)},
                    {"attributes", {
                        {{"key", "messaging.system"}, {"value", {{"stringValue", "rabbitmq"}}}},
                        {{"key", "order.action"}, {"value", {{"stringValue", action}}}}
                    }},
                    {"status", {{"code", 1}}}
                }}}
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
            "# HELP producer_messages_sent_total Total messages published to RabbitMQ\n"
            "# TYPE producer_messages_sent_total counter\n"
            "producer_messages_sent_total " + std::to_string(messages_sent.load()) + "\n"
            "# HELP producer_errors_total Total RabbitMQ publish errors\n"
            "# TYPE producer_errors_total counter\n"
            "producer_errors_total " + std::to_string(publish_errors.load()) + "\n";
        res.set_content(body, "text/plain; version=0.0.4");
    });
    svr.listen("0.0.0.0", port);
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
                if (amqp_get_rpc_reply(conn).reply_type == AMQP_RESPONSE_NORMAL) {
                    amqp_queue_declare(conn, 1, amqp_cstring_bytes("orders_queue"),
                                       0, 1, 0, 0, amqp_empty_table);
                    if (amqp_get_rpc_reply(conn).reply_type == AMQP_RESPONSE_NORMAL) {
                        std::cout << json{{"level", "info"}, {"service", "producer"},
                                          {"msg", "Connected to RabbitMQ"}}.dump() << std::endl;
                        return conn;
                    }
                }
            }
        }
        amqp_destroy_connection(conn);
        std::cerr << json{{"level", "warn"}, {"service", "producer"},
                          {"msg", "RabbitMQ unavailable, retrying in 3s"}}.dump() << std::endl;
        std::this_thread::sleep_for(std::chrono::seconds(3));
    }
}

int main() {
    std::string rmq_host = get_env("RABBITMQ_HOST", "rabbitmq");
    int rmq_port = std::stoi(get_env("RABBITMQ_PORT", "5672"));
    std::string rmq_user = get_env("RABBITMQ_USER", "guest");
    std::string rmq_pass = get_env("RABBITMQ_PASS", "guest");
    std::string tempo_host = get_env("TEMPO_HOST", "tempo");

    std::thread metrics_thread(start_metrics_server, 8001);
    metrics_thread.detach();

    amqp_connection_state_t conn = connect_rabbitmq(rmq_host, rmq_port, rmq_user, rmq_pass);

    std::mt19937 rng(std::random_device{}());
    std::uniform_int_distribution<int> action_dist(0, 2);
    std::uniform_int_distribution<int> user_dist(1, 500);
    std::uniform_real_distribution<double> amount_dist(10.0, 1500.0);
    std::vector<std::string> statuses = {"paid", "shipped", "delivered", "cancelled"};

    amqp_basic_properties_t props;
    props._flags = AMQP_BASIC_CONTENT_TYPE_FLAG | AMQP_BASIC_DELIVERY_MODE_FLAG;
    props.content_type = amqp_cstring_bytes("application/json");
    props.delivery_mode = 2;

    while (true) {
        std::string trace_id = random_hex(16);
        std::string span_id = random_hex(8);
        uint64_t start = now_ns();

        json payload;
        if (action_dist(rng) < 2) {
            payload = {
                {"action", "create"},
                {"customer_name", "Customer_" + std::to_string(user_dist(rng))},
                {"amount", std::round(amount_dist(rng) * 100.0) / 100.0}
            };
        } else {
            payload = {
                {"action", "update"},
                {"status", statuses[user_dist(rng) % statuses.size()]}
            };
        }
        payload["trace_id"] = trace_id;
        payload["parent_span_id"] = span_id;

        std::string body = payload.dump();
        int res = amqp_basic_publish(conn, 1, amqp_empty_bytes,
                                     amqp_cstring_bytes("orders_queue"),
                                     0, 0, &props, amqp_cstring_bytes(body.c_str()));
        uint64_t end = now_ns();

        if (res == AMQP_STATUS_OK) {
            messages_sent++;
            send_span(tempo_host, trace_id, span_id, "publish_order",
                      start, end, payload["action"].get<std::string>());
            std::cout << json{{"level", "info"}, {"service", "producer"},
                              {"trace_id", trace_id}, {"msg", "Published event"},
                              {"action", payload["action"]}}.dump() << std::endl;
        } else {
            publish_errors++;
            std::cerr << json{{"level", "error"}, {"service", "producer"},
                              {"trace_id", trace_id},
                              {"msg", "Publish failed, reconnecting"}}.dump() << std::endl;
            amqp_destroy_connection(conn);
            conn = connect_rabbitmq(rmq_host, rmq_port, rmq_user, rmq_pass);
        }

        std::this_thread::sleep_for(std::chrono::seconds(2));
    }
}