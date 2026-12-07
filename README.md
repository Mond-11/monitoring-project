# Прикладна інформаційна система моніторингу БД та сервісів

Контейнеризована інформаційна система для генерації навантаження на базу даних, обміну повідомленнями між мікросервісами та комплексного моніторингу (метрики, логи, розподілений трейсинг) із контролем доступу для авторизованих користувачів.

## Архітектура системи

```mermaid
flowchart LR
    User([Користувач]) -->|HTTP :8080| Nginx[Nginx Reverse Proxy]
    Nginx -->|auth_request| Auth[C++ Auth Service\nSQLite]
    Nginx -->|X-WEBAUTH-USER| Grafana[Grafana]

    Producer[C++ Producer] -->|AMQP| RabbitMQ[(RabbitMQ\norders_queue)]
    RabbitMQ -->|AMQP| Consumer[C++ Consumer]
    Consumer -->|SQL| Postgres[(PostgreSQL 16)]

    Postgres --> PgExp[postgres_exporter]
    PgExp & RabbitMQ & Producer & Consumer & Auth -->|scrape /metrics| Prometheus[(Prometheus TSDB)]
    Producer & Consumer -->|OTLP HTTP JSON| Tempo[(Grafana Tempo)]
    Producer & Consumer & Auth -->|Docker stdout JSON| Promtail[Promtail] --> Loki[(Grafana Loki)]

    Prometheus & Loki & Tempo --> Grafana
```

## Реалізовані компоненти та стек технологій

| Компонент | Технологія | Призначення |
| :--- | :--- | :--- |
| **СУБД** | PostgreSQL 16 | Зберігання основних даних (`app_db`, таблиця `orders`). |
| **Брокер повідомлень** | RabbitMQ 3.13 | Асинхронний обмін подіями між сервісами через чергу `orders_queue`. |
| **Генерація та обробка даних** | C++17 (`producer`, `consumer`) | `producer` генерує події створення/оновлення замовлень; `consumer` обробляє чергу та виконує `INSERT`/`UPDATE` у PostgreSQL (`libpqxx`, `rabbitmq-c`). |
| **Сервер авторизації** | C++17 (`auth-service`) + SQLite | Реєстрація, автентифікація (SHA-256 + токени сесій), перевірка доступу через Nginx `auth_request`. |
| **Reverse Proxy** | Nginx | Єдина точка входу (`:8080`), блокування неавторизованого доступу до Grafana та прокидання `X-WEBAUTH-USER`. |
| **Збір і зберігання метрик** | Prometheus + `postgres_exporter` | Збір метрик БД, черг RabbitMQ та кастомних метрик C++ сервісів у вбудовану Time Series DB. |
| **Агрегація логів** | Grafana Loki + Promtail | Автоматичний збір JSON-логів усіх Docker-контейнерів із прив'язкою до `trace_id`. |
| **Розподілений трейсинг** | Grafana Tempo | Відстеження повного життєвого циклу події (`producer` → `RabbitMQ` → `consumer` → `PostgreSQL`) через OTLP/HTTP. |
| **Візуалізація** | Grafana | Попередньо налаштовані Data Sources (Prometheus, Loki, Tempo) та дашборд `System & DB Monitoring Overview`. |
| **Контейнеризація** | Docker & Docker Compose | Multi-stage збірка C++ сервісів та оркестрація всього стеку однією командою. |

## Структура проєкту

```text
monitoring-project/
├── docker-compose.yml
├── auth-service/               # C++ сервер авторизації (cpp-httplib, SQLite, OpenSSL)
├── producer/                   # C++ генератор подій (rabbitmq-c, OTLP, Prometheus metrics)
├── consumer/                   # C++ обробник черги (rabbitmq-c, libpqxx, OTLP, Prometheus metrics)
├── config/
│   ├── init.sql                # Схема таблиці orders для PostgreSQL
│   ├── nginx.conf              # Конфігурація Nginx + auth_request
│   ├── prometheus.yml          # Таргети збору метрик
│   ├── loki-config.yaml        # Конфігурація Grafana Loki
│   ├── promtail-config.yaml    # Збір логів з Docker socket
│   ├── tempo.yaml              # Конфігурація Grafana Tempo (OTLP :4318)
│   └── grafana/provisioning/   # Автоматичне підключення Data Sources та дашборда
└── docs/screenshots/           # Скріншоти роботи системи
```

## Швидкий запуск

### Вимоги
* Docker Engine та Docker Compose v2

### Запуск системи
```bash
git clone <url-репозиторію>
cd monitoring-project
docker compose up -d --build
```

### Повне очищення (разом із томами даних)
```bash
docker compose down -v
```

## Доступ до сервісів

| Сервіс | URL | Облікові дані |
| :--- | :--- | :--- |
| **Система моніторингу (Grafana через Nginx)** | http://localhost:8080 | `admin` / `admin123` (або реєстрація нового користувача) |
| **Вихід із системи (Logout)** | http://localhost:8080/api/logout | — |
| **Prometheus** | http://localhost:9090 | Без авторизації |
| **RabbitMQ Management UI** | http://localhost:15672 | `guest` / `guest` |

## Демонстрація роботи

### 1. Авторизація доступу (`Nginx` + `C++ auth-service` + `SQLite`)
Неавторизовані запити на `http://localhost:8080` автоматично перенаправляються на сторінку входу:

![Сторінка авторизації](docs/screenshots/login.png)

### 2. Головний дашборд Grafana
Відображення швидкості подій, операцій у PostgreSQL, стану черги RabbitMQ, статистики авторизацій та потоку логів Loki в реальному часі:

![Головний дашборд Grafana](docs/screenshots/main_dashboard.png)

### 3. Кореляція логів (Loki) та розподілених трейсів (Tempo)
Перехід за `trace_id` безпосередньо з JSON-логу `consumer`/`producer` у граф виконання трейсу:

![Loki та Tempo Split View](docs/screenshots/split_view.png)

### 4. Стан таргетів збору метрик у Prometheus
Усі 6 компонентів системи (`auth-service`, `consumer`, `postgres`, `producer`, `prometheus`, `rabbitmq`) успішно опитуються:

![Таргети Prometheus](docs/screenshots/prometheus_targets.png)

### 5. Обмін повідомленнями через RabbitMQ
Активна черга `orders_queue` з метриками публікації, доставки та підтвердження (`ack`):

![Черга orders_queue у RabbitMQ](docs/screenshots/orders_queue.png)