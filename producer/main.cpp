#include <amqp.h>
#include <amqp_tcp_socket.h>
#include <httplib.h>
#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <random>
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
    props.delivery_mode = 2; // persistent

    while (true) {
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

        std::string body = payload.dump();
        int res = amqp_basic_publish(conn, 1, amqp_empty_bytes,
                                     amqp_cstring_bytes("orders_queue"),
                                     0, 0, &props, amqp_cstring_bytes(body.c_str()));

        if (res == AMQP_STATUS_OK) {
            messages_sent++;
            std::cout << json{{"level", "info"}, {"service", "producer"},
                              {"msg", "Published event"}, {"payload", payload}}.dump() << std::endl;
        } else {
            publish_errors++;
            std::cerr << json{{"level", "error"}, {"service", "producer"},
                              {"msg", "Publish failed, reconnecting"}}.dump() << std::endl;
            amqp_destroy_connection(conn);
            conn = connect_rabbitmq(rmq_host, rmq_port, rmq_user, rmq_pass);
        }

        std::this_thread::sleep_for(std::chrono::seconds(2));
    }
}