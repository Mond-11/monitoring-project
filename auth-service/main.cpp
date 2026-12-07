#include <httplib.h>
#include <nlohmann/json.hpp>
#include <openssl/rand.h>
#include <openssl/sha.h>
#include <sqlite3.h>

#include <atomic>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <sstream>
#include <string>

using json = nlohmann::json;

std::mutex db_mutex;
sqlite3* db = nullptr;

std::atomic<uint64_t> login_success{0};
std::atomic<uint64_t> login_failed{0};
std::atomic<uint64_t> register_total{0};

std::string sha256_hex(const std::string& input) {
    unsigned char hash[SHA256_DIGEST_LENGTH];
    SHA256(reinterpret_cast<const unsigned char*>(input.data()), input.size(), hash);
    std::ostringstream oss;
    oss << std::hex << std::setfill('0');
    for (unsigned char c : hash) oss << std::setw(2) << static_cast<int>(c);
    return oss.str();
}

std::string generate_token() {
    unsigned char buf[32];
    RAND_bytes(buf, sizeof(buf));
    std::ostringstream oss;
    oss << std::hex << std::setfill('0');
    for (unsigned char c : buf) oss << std::setw(2) << static_cast<int>(c);
    return oss.str();
}

std::string extract_cookie(const std::string& cookie_header, const std::string& name) {
    std::string prefix = name + "=";
    size_t pos = cookie_header.find(prefix);
    if (pos == std::string::npos) return "";
    size_t start = pos + prefix.size();
    size_t end = cookie_header.find(';', start);
    return cookie_header.substr(start, end == std::string::npos ? std::string::npos : end - start);
}

void init_db(const std::string& path) {
    if (sqlite3_open(path.c_str(), &db) != SQLITE_OK) {
        std::cerr << "Cannot open SQLite DB: " << sqlite3_errmsg(db) << std::endl;
        std::exit(1);
    }

    const char* sql =
        "CREATE TABLE IF NOT EXISTS users ("
        "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
        "  username TEXT UNIQUE NOT NULL,"
        "  password_hash TEXT NOT NULL"
        ");"
        "CREATE TABLE IF NOT EXISTS sessions ("
        "  token TEXT PRIMARY KEY,"
        "  username TEXT NOT NULL,"
        "  created_at DATETIME DEFAULT CURRENT_TIMESTAMP"
        ");";

    char* err = nullptr;
    if (sqlite3_exec(db, sql, nullptr, nullptr, &err) != SQLITE_OK) {
        std::cerr << "SQLite init error: " << err << std::endl;
        sqlite3_free(err);
        std::exit(1);
    }

    // Створюємо дефолтного користувача admin / admin123, якщо його ще немає
    sqlite3_stmt* stmt = nullptr;
    std::string default_hash = sha256_hex("admin:admin123");
    sqlite3_prepare_v2(db, "INSERT OR IGNORE INTO users (username, password_hash) VALUES ('admin', ?)", -1, &stmt, nullptr);
    sqlite3_bind_text(stmt, 1, default_hash.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);

    std::cout << json{{"level", "info"}, {"service", "auth-service"},
                      {"msg", "SQLite initialized"}}.dump() << std::endl;
}

const char* LOGIN_HTML = R"HTML(
<!DOCTYPE html>
<html lang="uk">
<head>
  <meta charset="UTF-8">
  <title>Авторизація | Система моніторингу</title>
  <style>
    body { font-family: system-ui, sans-serif; background: #111217; color: #e0e0e0;
           display: flex; justify-content: center; align-items: center; height: 100vh; margin: 0; }
    .card { background: #181b1f; padding: 32px; border-radius: 8px; width: 320px;
            box-shadow: 0 4px 20px rgba(0,0,0,0.5); border: 1px solid #2c3235; }
    h2 { margin-top: 0; text-align: center; }
    input { width: 100%; padding: 10px; margin: 8px 0; box-sizing: border-box;
            background: #0b0c0e; border: 1px solid #3c4245; color: #fff; border-radius: 4px; }
    button { width: 100%; padding: 10px; margin-top: 10px; border: none; border-radius: 4px;
             cursor: pointer; font-weight: bold; }
    .btn-login { background: #3871dc; color: #fff; }
    .btn-reg { background: #2c3235; color: #e0e0e0; }
    #msg { margin-top: 12px; text-align: center; font-size: 14px; color: #ff7383; }
  </style>
</head>
<body>
  <div class="card">
    <h2>Вхід у систему</h2>
    <input id="user" placeholder="Логін (дефолт: admin)" />
    <input id="pass" type="password" placeholder="Пароль (дефолт: admin123)" />
    <button class="btn-login" onclick="auth('/api/login')">Увійти</button>
    <button class="btn-reg" onclick="auth('/api/register')">Зареєструватися</button>
    <div id="msg"></div>
  </div>
  <script>
    async function auth(url) {
      const username = document.getElementById('user').value.trim();
      const password = document.getElementById('pass').value;
      const res = await fetch(url, {
        method: 'POST',
        headers: {'Content-Type': 'application/json'},
        body: JSON.stringify({username, password})
      });
      const data = await res.json();
      if (res.ok) {
        window.location.href = '/';
      } else {
        document.getElementById('msg').innerText = data.error || 'Помилка';
      }
    }
  </script>
</body>
</html>
)HTML";

int main() {
    init_db("/data/auth.db");

    httplib::Server svr;

    svr.Get("/login", [](const httplib::Request&, httplib::Response& res) {
        res.set_content(LOGIN_HTML, "text/html; charset=utf-8");
    });

    svr.Post("/api/register", [](const httplib::Request& req, httplib::Response& res) {
        try {
            auto body = json::parse(req.body);
            std::string username = body.at("username").get<std::string>();
            std::string password = body.at("password").get<std::string>();

            if (username.empty() || password.size() < 4) {
                res.status = 400;
                res.set_content(json{{"error", "Мінімум 4 символи для пароля"}}.dump(), "application/json");
                return;
            }

            std::string hash = sha256_hex(username + ":" + password);
            std::string token = generate_token();

            std::lock_guard<std::mutex> lock(db_mutex);
            sqlite3_stmt* stmt = nullptr;
            sqlite3_prepare_v2(db, "INSERT INTO users (username, password_hash) VALUES (?, ?)", -1, &stmt, nullptr);
            sqlite3_bind_text(stmt, 1, username.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 2, hash.c_str(), -1, SQLITE_TRANSIENT);
            int rc = sqlite3_step(stmt);
            sqlite3_finalize(stmt);

            if (rc != SQLITE_DONE) {
                res.status = 409;
                res.set_content(json{{"error", "Користувач вже існує"}}.dump(), "application/json");
                return;
            }

            sqlite3_prepare_v2(db, "INSERT INTO sessions (token, username) VALUES (?, ?)", -1, &stmt, nullptr);
            sqlite3_bind_text(stmt, 1, token.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 2, username.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_step(stmt);
            sqlite3_finalize(stmt);

            register_total++;
            std::cout << json{{"level", "info"}, {"service", "auth-service"},
                              {"msg", "User registered"}, {"user", username}}.dump() << std::endl;

            res.set_header("Set-Cookie", "session_token=" + token + "; Path=/; HttpOnly; SameSite=Lax");
            res.set_content(json{{"status", "ok"}, {"token", token}}.dump(), "application/json");
        } catch (...) {
            res.status = 400;
            res.set_content(json{{"error", "Invalid JSON"}}.dump(), "application/json");
        }
    });

    svr.Post("/api/login", [](const httplib::Request& req, httplib::Response& res) {
        try {
            auto body = json::parse(req.body);
            std::string username = body.at("username").get<std::string>();
            std::string password = body.at("password").get<std::string>();
            std::string hash = sha256_hex(username + ":" + password);

            std::lock_guard<std::mutex> lock(db_mutex);
            sqlite3_stmt* stmt = nullptr;
            sqlite3_prepare_v2(db, "SELECT 1 FROM users WHERE username = ? AND password_hash = ?", -1, &stmt, nullptr);
            sqlite3_bind_text(stmt, 1, username.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 2, hash.c_str(), -1, SQLITE_TRANSIENT);
            bool valid = (sqlite3_step(stmt) == SQLITE_ROW);
            sqlite3_finalize(stmt);

            if (!valid) {
                login_failed++;
                std::cout << json{{"level", "warn"}, {"service", "auth-service"},
                                  {"msg", "Login failed"}, {"user", username}}.dump() << std::endl;
                res.status = 401;
                res.set_content(json{{"error", "Невірний логін або пароль"}}.dump(), "application/json");
                return;
            }

            std::string token = generate_token();
            sqlite3_prepare_v2(db, "INSERT INTO sessions (token, username) VALUES (?, ?)", -1, &stmt, nullptr);
            sqlite3_bind_text(stmt, 1, token.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 2, username.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_step(stmt);
            sqlite3_finalize(stmt);

            login_success++;
            std::cout << json{{"level", "info"}, {"service", "auth-service"},
                              {"msg", "User logged in"}, {"user", username}}.dump() << std::endl;

            res.set_header("Set-Cookie", "session_token=" + token + "; Path=/; HttpOnly; SameSite=Lax");
            res.set_content(json{{"status", "ok"}, {"token", token}}.dump(), "application/json");
        } catch (...) {
            res.status = 400;
            res.set_content(json{{"error", "Invalid JSON"}}.dump(), "application/json");
        }
    });

    svr.Get("/api/verify", [](const httplib::Request& req, httplib::Response& res) {
        std::string token;
        if (req.has_header("Cookie")) {
            token = extract_cookie(req.get_header_value("Cookie"), "session_token");
        }
        if (token.empty() && req.has_header("Authorization")) {
            std::string auth = req.get_header_value("Authorization");
            if (auth.rfind("Bearer ", 0) == 0) token = auth.substr(7);
        }

        if (token.empty()) {
            res.status = 401;
            return;
        }

        std::lock_guard<std::mutex> lock(db_mutex);
        sqlite3_stmt* stmt = nullptr;
        sqlite3_prepare_v2(db, "SELECT username FROM sessions WHERE token = ?", -1, &stmt, nullptr);
        sqlite3_bind_text(stmt, 1, token.c_str(), -1, SQLITE_TRANSIENT);

        if (sqlite3_step(stmt) == SQLITE_ROW) {
            std::string username = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
            sqlite3_finalize(stmt);
            res.set_header("X-WEBAUTH-USER", username);
            res.status = 200;
            return;
        }
        sqlite3_finalize(stmt);
        res.status = 401;
    });

    svr.Get("/api/logout", [](const httplib::Request& req, httplib::Response& res) {
        if (req.has_header("Cookie")) {
            std::string token = extract_cookie(req.get_header_value("Cookie"), "session_token");
            if (!token.empty()) {
                std::lock_guard<std::mutex> lock(db_mutex);
                sqlite3_stmt* stmt = nullptr;
                sqlite3_prepare_v2(db, "DELETE FROM sessions WHERE token = ?", -1, &stmt, nullptr);
                sqlite3_bind_text(stmt, 1, token.c_str(), -1, SQLITE_TRANSIENT);
                sqlite3_step(stmt);
                sqlite3_finalize(stmt);
            }
        }
        res.set_header("Set-Cookie", "session_token=; Path=/; Max-Age=0");
        res.set_redirect("/login");
    });

    svr.Get("/metrics", [](const httplib::Request&, httplib::Response& res) {
        std::string body =
            "# HELP auth_login_success_total Total successful logins\n"
            "# TYPE auth_login_success_total counter\n"
            "auth_login_success_total " + std::to_string(login_success.load()) + "\n"
            "# HELP auth_login_failed_total Total failed logins\n"
            "# TYPE auth_login_failed_total counter\n"
            "auth_login_failed_total " + std::to_string(login_failed.load()) + "\n"
            "# HELP auth_register_total Total registered users\n"
            "# TYPE auth_register_total counter\n"
            "auth_register_total " + std::to_string(register_total.load()) + "\n";
        res.set_content(body, "text/plain; version=0.0.4");
    });

    std::cout << json{{"level", "info"}, {"service", "auth-service"},
                      {"msg", "Listening on port 8000"}}.dump() << std::endl;
    svr.listen("0.0.0.0", 8000);
}