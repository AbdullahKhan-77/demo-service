// match_server.cpp
// =============================================================================
// A small but complete match server for team-based capture-point matches.
//
// What it does, in order:
//   1. Reads configuration from command-line flags and environment variables.
//   2. Connects a set of simulated players and gives each an Elo rating.
//   3. Matchmakes players into balanced teams using widening rating bands.
//   4. Plays every match tick by tick: movement, capture points, scoring.
//      Player inputs travel through a real binary protocol with CRC32 checks.
//   5. Updates ratings and saves every match result to the database through a
//      connection pool, then prints metrics.
//
// Build (Linux / WSL):  g++ -g -O0 -o build/match_server match_server.cpp
// Run:                  mkdir -p logs && DB_URL=memory://local ./build/match_server
// =============================================================================

#include "roota_handler.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <iomanip>
#include <iostream>
#include <map>
#include <memory>
#include <numeric>
#include <optional>
#include <random>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

namespace match {

// -----------------------------------------------------------------------------
// Logging
// -----------------------------------------------------------------------------

// Lines look like glog output:
//   I1208 14:22:31.482913  4412 match_server.cpp:343] message
// severity letter, month+day, time with microseconds, process id, source line.

enum class Level { Debug = 0, Info = 1, Warning = 2, Error = 3 };

inline int current_pid() {
#ifdef _WIN32
    return _getpid();
#else
    return static_cast<int>(getpid());
#endif
}

class Logger {
public:
    static Logger& instance() {
        static Logger logger;
        return logger;
    }

    void set_level(Level level) { level_ = level; }
    bool enabled(Level level) const { return static_cast<int>(level) >= static_cast<int>(level_); }

    void write(Level level, const char* file, int line, const std::string& message) {
        if (!enabled(level)) {
            return;
        }
        std::cerr << prefix(level, file, line) << message << '\n';
    }

private:
    Logger() = default;

    static std::string prefix(Level level, const char* file, int line) {
        using namespace std::chrono;
        auto now = system_clock::now();
        std::time_t seconds = system_clock::to_time_t(now);
        long micros = static_cast<long>(duration_cast<microseconds>(now.time_since_epoch()).count() % 1000000);
        std::tm local = *std::localtime(&seconds);
        char stamp[16];
        std::strftime(stamp, sizeof(stamp), "%m%d %H:%M:%S", &local);

        const char* base = std::strrchr(file, '/');
        const char* back = std::strrchr(file, '\\');
        if (back != nullptr && (base == nullptr || back > base)) base = back;
        base = base ? base + 1 : file;

        std::ostringstream out;
        out << "IIWE"[static_cast<int>(level)] << stamp << '.' << std::setw(6) << std::setfill('0') << micros
            << ' ' << std::setw(5) << std::setfill(' ') << current_pid() << ' ' << base << ':' << line << "] ";
        return out.str();
    }

    Level level_ = Level::Info;
};

// Collects one message with operator<< and writes it when the statement ends.
class LogLine {
public:
    LogLine(Level level, const char* file, int line) : level_(level), file_(file), line_(line) {}
    ~LogLine() { Logger::instance().write(level_, file_, line_, stream_.str()); }
    std::ostream& stream() { return stream_; }

private:
    Level level_;
    const char* file_;
    int line_;
    std::ostringstream stream_;
};

#define LOG_DEBUG   ::match::LogLine(::match::Level::Debug, __FILE__, __LINE__).stream()
#define LOG_INFO    ::match::LogLine(::match::Level::Info, __FILE__, __LINE__).stream()
#define LOG_WARNING ::match::LogLine(::match::Level::Warning, __FILE__, __LINE__).stream()
#define LOG_ERROR   ::match::LogLine(::match::Level::Error, __FILE__, __LINE__).stream()

// The transport layer prints its own lines straight to stdout, in its own format.
void net_trace(const std::string& message) {
    std::printf("net: %s\n", message.c_str());
    std::fflush(stdout);
}

// -----------------------------------------------------------------------------
// String and number helpers
// -----------------------------------------------------------------------------

std::string trim(const std::string& text) {
    const char* spaces = " \t\r\n";
    std::size_t begin = text.find_first_not_of(spaces);
    if (begin == std::string::npos) {
        return "";
    }
    std::size_t end = text.find_last_not_of(spaces);
    return text.substr(begin, end - begin + 1);
}

std::string to_lower(std::string text) {
    std::transform(text.begin(), text.end(), text.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return text;
}

bool starts_with(const std::string& text, const std::string& prefix) {
    return text.size() >= prefix.size() && text.compare(0, prefix.size(), prefix) == 0;
}

std::vector<std::string> split(const std::string& text, char separator) {
    std::vector<std::string> parts;
    std::string current;
    for (char c : text) {
        if (c == separator) {
            parts.push_back(current);
            current.clear();
        } else {
            current.push_back(c);
        }
    }
    parts.push_back(current);
    return parts;
}

std::string join(const std::vector<std::string>& parts, const std::string& separator) {
    std::string out;
    for (std::size_t i = 0; i < parts.size(); ++i) {
        if (i > 0) {
            out += separator;
        }
        out += parts[i];
    }
    return out;
}

std::optional<long> parse_long(const std::string& text) {
    std::string value = trim(text);
    if (value.empty()) {
        return std::nullopt;
    }
    char* end = nullptr;
    long parsed = std::strtol(value.c_str(), &end, 10);
    if (end == nullptr || *end != '\0') {
        return std::nullopt;
    }
    return parsed;
}

std::string format_fixed(double value, int decimals) {
    std::ostringstream out;
    out << std::fixed << std::setprecision(decimals) << value;
    return out.str();
}

std::string format_duration_ms(double milliseconds) {
    if (milliseconds < 1.0) {
        return format_fixed(milliseconds * 1000.0, 0) + " us";
    }
    if (milliseconds < 1000.0) {
        return format_fixed(milliseconds, 1) + " ms";
    }
    return format_fixed(milliseconds / 1000.0, 2) + " s";
}

// -----------------------------------------------------------------------------
// In-memory database
// -----------------------------------------------------------------------------

using Row = std::map<std::string, std::string>;

class Database {
public:
    Database(std::string url, int max_sessions)
        : handle_base(1000), url_(std::move(url)), max_sessions_(max_sessions), next_session_(1) {}

    // First connection handle number handed out by this database.
    int handle_base;

    const std::string& url() const { return url_; }

    int open_session() {
        if (static_cast<int>(open_sessions_.size()) >= max_sessions_) {
            throw std::runtime_error("database: too many open sessions");
        }
        int session = next_session_++;
        open_sessions_.insert(session);
        return session;
    }

    void close_session(int session) {
        open_sessions_.erase(session);
    }

    bool is_open(int session) const {
        return open_sessions_.count(session) > 0;
    }

    void insert(int session, const std::string& table, Row row) {
        require_session(session);
        row["_id"] = std::to_string(tables_[table].size() + 1);
        tables_[table].push_back(std::move(row));
    }

    std::vector<Row> select(int session, const std::string& table, const std::string& column,
                            const std::string& value) const {
        require_session(session);
        std::vector<Row> matches;
        auto it = tables_.find(table);
        if (it == tables_.end()) {
            return matches;
        }
        for (const Row& row : it->second) {
            auto cell = row.find(column);
            if (cell != row.end() && cell->second == value) {
                matches.push_back(row);
            }
        }
        return matches;
    }

    std::size_t count(const std::string& table) const {
        auto it = tables_.find(table);
        return it == tables_.end() ? 0 : it->second.size();
    }

    std::size_t open_session_count() const { return open_sessions_.size(); }

private:
    void require_session(int session) const {
        if (open_sessions_.count(session) == 0) {
            throw std::runtime_error("database: session " + std::to_string(session) + " is not open");
        }
    }

    std::string url_;
    int max_sessions_;
    int next_session_;
    std::set<int> open_sessions_;
    std::map<std::string, std::vector<Row>> tables_;
};

// -----------------------------------------------------------------------------
// Configuration
// -----------------------------------------------------------------------------

struct Config {
    std::string db_url;
    std::string region = "eu-central";
    int max_players = 64;
    int match_size = 4;          // players per match, split into two teams
    int tick_rate = 20;          // simulation ticks per second
    int match_seconds = 30;      // simulated length of each match
    int pool_size = 4;           // database connections
    std::uint32_t seed = 42;     // keeps every run identical
    bool verbose = false;

    Database* db = nullptr;

    void apply_args(int argc, char** argv) {
        for (int i = 1; i < argc; ++i) {
            std::string arg = argv[i];
            auto value_of = [&](const std::string& flag) -> std::optional<std::string> {
                if (starts_with(arg, flag + "=")) {
                    return arg.substr(flag.size() + 1);
                }
                return std::nullopt;
            };
            if (arg == "--verbose" || arg == "-v") {
                verbose = true;
            } else if (auto v = value_of("--players")) {
                max_players = static_cast<int>(parse_long(*v).value_or(max_players));
            } else if (auto v = value_of("--match-size")) {
                match_size = static_cast<int>(parse_long(*v).value_or(match_size));
            } else if (auto v = value_of("--tick-rate")) {
                tick_rate = static_cast<int>(parse_long(*v).value_or(tick_rate));
            } else if (auto v = value_of("--seconds")) {
                match_seconds = static_cast<int>(parse_long(*v).value_or(match_seconds));
            } else if (auto v = value_of("--pool")) {
                pool_size = static_cast<int>(parse_long(*v).value_or(pool_size));
            } else if (auto v = value_of("--seed")) {
                seed = static_cast<std::uint32_t>(parse_long(*v).value_or(seed));
            } else if (auto v = value_of("--region")) {
                region = to_lower(trim(*v));
            } else {
                LOG_WARNING << "ignoring unknown argument '" << arg << "'";
            }
        }
    }

    void apply_env() {
        if (const char* env = std::getenv("MATCH_REGION")) {
            region = to_lower(trim(env));
        } else {
            LOG_INFO << "MATCH_REGION unset, using " << region;
        }
        if (const char* env = std::getenv("MATCH_POOL_SIZE")) {
            pool_size = static_cast<int>(parse_long(env).value_or(pool_size));
        }
    }

    void validate() const {
        std::vector<std::string> problems;
        if (max_players < 2) problems.push_back("players must be at least 2");
        if (match_size < 2 || match_size % 2 != 0) problems.push_back("match size must be an even number >= 2");
        if (tick_rate < 1 || tick_rate > 128) problems.push_back("tick rate must be between 1 and 128");
        if (match_seconds < 1) problems.push_back("match length must be at least 1 second");
        if (pool_size < 1) problems.push_back("pool size must be at least 1");
        if (!problems.empty()) {
            throw std::invalid_argument("invalid configuration: " + join(problems, "; "));
        }
    }

    // Loads settings and opens the database.
    void init() {
        apply_env();
        const char* env = std::getenv("DB_URL");
        db_url = env ? trim(env) : "";
        if (db_url.empty()) {
            LOG_WARNING << "DB_URL is not set";
            return;
        }
        db = new Database(db_url, pool_size);
        LOG_INFO << "database ready at " << db_url;
    }

    std::string summary() const {
        std::ostringstream out;
        out << "region=" << region
            << " players=" << max_players
            << " match_size=" << match_size
            << " tick_rate=" << tick_rate
            << " seconds=" << match_seconds
            << " pool=" << pool_size
            << " seed=" << seed;
        return out.str();
    }
};

// -----------------------------------------------------------------------------
// Connection pool
// -----------------------------------------------------------------------------

struct Connection {
    int id = 0;
    int session = 0;
    bool in_use = false;
    std::uint64_t uses = 0;
    std::chrono::steady_clock::time_point leased_at{};
};

class ConnectionPool {
public:
    ConnectionPool(Config* config, std::size_t capacity) : config_(config), capacity_(capacity) {}

    ~ConnectionPool() {
        for (auto& connection : connections_) {
            if (config_->db != nullptr && config_->db->is_open(connection->session)) {
                config_->db->close_session(connection->session);
            }
        }
    }

    Connection* acquire() {
        for (auto& connection : connections_) {
            if (!connection->in_use) {
                lease(*connection);
                return connection.get();
            }
        }
        if (connections_.size() >= capacity_) {
            ++exhausted_;
            throw std::runtime_error("connection pool exhausted");
        }
        // Open a new connection against the shared database.
        int base = config_->db->handle_base;
        auto connection = std::make_unique<Connection>();
        connection->id = base + static_cast<int>(connections_.size());
        connection->session = config_->db->open_session();
        lease(*connection);
        connections_.push_back(std::move(connection));
        LOG_DEBUG << "pool: opened connection " << connections_.back()->id;
        return connections_.back().get();
    }

    void release(Connection* connection) {
        if (connection == nullptr || !connection->in_use) {
            return;
        }
        auto held = std::chrono::steady_clock::now() - connection->leased_at;
        total_held_ms_ += std::chrono::duration<double, std::milli>(held).count();
        connection->in_use = false;
    }

    std::size_t in_use() const {
        return static_cast<std::size_t>(std::count_if(connections_.begin(), connections_.end(),
                                                      [](const auto& c) { return c->in_use; }));
    }

    std::size_t open() const { return connections_.size(); }

    std::string stats() const {
        std::ostringstream out;
        out << "open=" << open() << "/" << capacity_
            << " in_use=" << in_use()
            << " leases=" << leases_
            << " exhausted=" << exhausted_
            << " avg_hold=" << format_duration_ms(leases_ ? total_held_ms_ / leases_ : 0.0);
        return out.str();
    }

private:
    void lease(Connection& connection) {
        connection.in_use = true;
        connection.uses += 1;
        connection.leased_at = std::chrono::steady_clock::now();
        ++leases_;
    }

    Config* config_;
    std::size_t capacity_;
    std::vector<std::unique_ptr<Connection>> connections_;
    std::uint64_t leases_ = 0;
    std::uint64_t exhausted_ = 0;
    double total_held_ms_ = 0.0;
};

// Leases a connection for the lifetime of a scope.
class ConnectionLease {
public:
    explicit ConnectionLease(ConnectionPool& pool) : pool_(pool), connection_(pool.acquire()) {}
    ~ConnectionLease() { pool_.release(connection_); }
    ConnectionLease(const ConnectionLease&) = delete;
    ConnectionLease& operator=(const ConnectionLease&) = delete;

    Connection* operator->() const { return connection_; }

private:
    ConnectionPool& pool_;
    Connection* connection_;
};

// -----------------------------------------------------------------------------
// Binary protocol
// -----------------------------------------------------------------------------

class Crc32 {
public:
    Crc32() {
        for (std::uint32_t i = 0; i < 256; ++i) {
            std::uint32_t value = i;
            for (int bit = 0; bit < 8; ++bit) {
                value = (value & 1u) ? (0xEDB88320u ^ (value >> 1)) : (value >> 1);
            }
            table_[i] = value;
        }
    }

    std::uint32_t compute(const std::vector<std::uint8_t>& bytes, std::size_t length) const {
        std::uint32_t crc = 0xFFFFFFFFu;
        for (std::size_t i = 0; i < length; ++i) {
            crc = table_[(crc ^ bytes[i]) & 0xFFu] ^ (crc >> 8);
        }
        return crc ^ 0xFFFFFFFFu;
    }

private:
    std::array<std::uint32_t, 256> table_{};
};

const Crc32& crc32() {
    static const Crc32 instance;
    return instance;
}

class ByteWriter {
public:
    void u8(std::uint8_t value) { bytes_.push_back(value); }

    void u16(std::uint16_t value) {
        u8(static_cast<std::uint8_t>(value & 0xFF));
        u8(static_cast<std::uint8_t>(value >> 8));
    }

    void u32(std::uint32_t value) {
        u16(static_cast<std::uint16_t>(value & 0xFFFF));
        u16(static_cast<std::uint16_t>(value >> 16));
    }

    void i16(std::int16_t value) { u16(static_cast<std::uint16_t>(value)); }

    void str(const std::string& value) {
        if (value.size() > 255) {
            throw std::length_error("protocol: string longer than 255 bytes");
        }
        u8(static_cast<std::uint8_t>(value.size()));
        bytes_.insert(bytes_.end(), value.begin(), value.end());
    }

    // Appends a CRC32 of everything written so far.
    std::vector<std::uint8_t> finish() {
        u32(crc32().compute(bytes_, bytes_.size()));
        return bytes_;
    }

private:
    std::vector<std::uint8_t> bytes_;
};

class ByteReader {
public:
    explicit ByteReader(const std::vector<std::uint8_t>& bytes) : bytes_(bytes) {
        if (bytes_.size() < 4) {
            throw std::runtime_error("protocol: packet too short for a checksum");
        }
        std::size_t body = bytes_.size() - 4;
        std::uint32_t expected = static_cast<std::uint32_t>(bytes_[body]) |
                                 (static_cast<std::uint32_t>(bytes_[body + 1]) << 8) |
                                 (static_cast<std::uint32_t>(bytes_[body + 2]) << 16) |
                                 (static_cast<std::uint32_t>(bytes_[body + 3]) << 24);
        if (crc32().compute(bytes_, body) != expected) {
            throw std::runtime_error("protocol: checksum mismatch");
        }
        end_ = body;
    }

    std::uint8_t u8() {
        need(1);
        return bytes_[pos_++];
    }

    std::uint16_t u16() {
        std::uint16_t low = u8();
        std::uint16_t high = u8();
        return static_cast<std::uint16_t>(low | (high << 8));
    }

    std::uint32_t u32() {
        std::uint32_t low = u16();
        std::uint32_t high = u16();
        return low | (high << 16);
    }

    std::int16_t i16() { return static_cast<std::int16_t>(u16()); }

    std::string str() {
        std::size_t length = u8();
        need(length);
        std::string value(bytes_.begin() + static_cast<long>(pos_), bytes_.begin() + static_cast<long>(pos_ + length));
        pos_ += length;
        return value;
    }

    bool done() const { return pos_ == end_; }

private:
    void need(std::size_t count) const {
        if (pos_ + count > end_) {
            throw std::runtime_error("protocol: packet ended early");
        }
    }

    const std::vector<std::uint8_t>& bytes_;
    std::size_t pos_ = 0;
    std::size_t end_ = 0;
};

enum class MessageType : std::uint8_t {
    Join = 1,
    Input = 2,
    Leave = 3,
    Chat = 4,
};

struct JoinRequest {
    std::uint32_t player_id = 0;
    std::string name;
    std::string region;
};

struct InputFrame {
    std::uint32_t player_id = 0;
    std::uint32_t tick = 0;
    std::int16_t move_x = 0;   // -100 .. 100
    std::int16_t move_y = 0;   // -100 .. 100
    std::uint8_t buttons = 0;  // bit 0: sprint
};

std::vector<std::uint8_t> encode(const JoinRequest& request) {
    ByteWriter writer;
    writer.u8(static_cast<std::uint8_t>(MessageType::Join));
    writer.u32(request.player_id);
    writer.str(request.name);
    writer.str(request.region);
    return writer.finish();
}

std::vector<std::uint8_t> encode(const InputFrame& frame) {
    ByteWriter writer;
    writer.u8(static_cast<std::uint8_t>(MessageType::Input));
    writer.u32(frame.player_id);
    writer.u32(frame.tick);
    writer.i16(frame.move_x);
    writer.i16(frame.move_y);
    writer.u8(frame.buttons);
    return writer.finish();
}

JoinRequest decode_join(const std::vector<std::uint8_t>& bytes) {
    ByteReader reader(bytes);
    if (reader.u8() != static_cast<std::uint8_t>(MessageType::Join)) {
        throw std::runtime_error("protocol: expected a join packet");
    }
    JoinRequest request;
    request.player_id = reader.u32();
    request.name = reader.str();
    request.region = reader.str();
    if (!reader.done()) {
        throw std::runtime_error("protocol: trailing bytes after join packet");
    }
    return request;
}

InputFrame decode_input(const std::vector<std::uint8_t>& bytes) {
    ByteReader reader(bytes);
    if (reader.u8() != static_cast<std::uint8_t>(MessageType::Input)) {
        throw std::runtime_error("protocol: expected an input packet");
    }
    InputFrame frame;
    frame.player_id = reader.u32();
    frame.tick = reader.u32();
    frame.move_x = reader.i16();
    frame.move_y = reader.i16();
    frame.buttons = reader.u8();
    if (!reader.done()) {
        throw std::runtime_error("protocol: trailing bytes after input packet");
    }
    return frame;
}

// -----------------------------------------------------------------------------
// Players and ratings
// -----------------------------------------------------------------------------

struct Player {
    std::uint32_t id = 0;
    std::string name;
    std::string region;
    double rating = 1500.0;
    int wins = 0;
    int losses = 0;
    int ping_ms = 40;
    bool connected = false;
};

class PlayerRegistry {
public:
    Player& add(Player player) {
        std::uint32_t id = player.id;
        auto inserted = players_.emplace(id, std::move(player));
        if (!inserted.second) {
            throw std::runtime_error("player " + std::to_string(id) + " is already registered");
        }
        order_.push_back(id);
        return inserted.first->second;
    }

    Player* find(std::uint32_t id) {
        auto it = players_.find(id);
        return it == players_.end() ? nullptr : &it->second;
    }

    const Player& get(std::uint32_t id) const {
        auto it = players_.find(id);
        if (it == players_.end()) {
            throw std::out_of_range("unknown player " + std::to_string(id));
        }
        return it->second;
    }

    Player& get(std::uint32_t id) {
        auto it = players_.find(id);
        if (it == players_.end()) {
            throw std::out_of_range("unknown player " + std::to_string(id));
        }
        return it->second;
    }

    const std::vector<std::uint32_t>& ids() const { return order_; }
    std::size_t size() const { return players_.size(); }

    double average_rating() const {
        if (players_.empty()) {
            return 0.0;
        }
        double total = 0.0;
        for (const auto& entry : players_) {
            total += entry.second.rating;
        }
        return total / static_cast<double>(players_.size());
    }

private:
    std::unordered_map<std::uint32_t, Player> players_;
    std::vector<std::uint32_t> order_;
};

class EloRating {
public:
    explicit EloRating(double k_factor = 32.0) : k_(k_factor) {}

    // Chance that a team rated `a` beats a team rated `b`.
    double expected(double a, double b) const {
        return 1.0 / (1.0 + std::pow(10.0, (b - a) / 400.0));
    }

    // Returns the rating change for the side rated `mine`.
    double delta(double mine, double theirs, bool won) const {
        double score = won ? 1.0 : 0.0;
        return k_ * (score - expected(mine, theirs));
    }

private:
    double k_;
};

// -----------------------------------------------------------------------------
// Matchmaking
// -----------------------------------------------------------------------------

struct MatchPlan {
    std::uint32_t match_id = 0;
    std::vector<std::uint32_t> team_a;
    std::vector<std::uint32_t> team_b;
    std::map<std::uint32_t, double> ratings;  // rating of every player at match time
    double rating_spread = 0.0;
};

class Matchmaker {
public:
    Matchmaker(PlayerRegistry& players, int match_size)
        : players_(players), match_size_(static_cast<std::size_t>(match_size)) {}

    void enqueue(std::uint32_t player_id) {
        queue_.push_back({player_id, 0});
    }

    std::size_t waiting() const { return queue_.size(); }

    // Runs one matchmaking pass. The allowed rating window widens the longer
    // the oldest player in a group has been waiting.
    std::vector<MatchPlan> step() {
        std::vector<MatchPlan> plans;
        for (auto& entry : queue_) {
            entry.waited_steps += 1;
        }
        std::vector<Entry> sorted(queue_.begin(), queue_.end());
        std::sort(sorted.begin(), sorted.end(), [this](const Entry& a, const Entry& b) {
            return players_.get(a.player_id).rating < players_.get(b.player_id).rating;
        });

        std::set<std::uint32_t> taken;
        for (std::size_t start = 0; start + match_size_ <= sorted.size(); ++start) {
            if (taken.count(sorted[start].player_id)) {
                continue;
            }
            std::vector<Entry> group;
            for (std::size_t i = start; i < sorted.size() && group.size() < match_size_; ++i) {
                if (!taken.count(sorted[i].player_id)) {
                    group.push_back(sorted[i]);
                }
            }
            if (group.size() < match_size_) {
                break;
            }
            double low = players_.get(group.front().player_id).rating;
            double high = players_.get(group.back().player_id).rating;
            int longest_wait = 0;
            for (const Entry& e : group) {
                longest_wait = std::max(longest_wait, e.waited_steps);
            }
            double window = 100.0 + 50.0 * longest_wait;
            if (high - low > window) {
                continue;
            }
            for (const Entry& e : group) {
                taken.insert(e.player_id);
            }
            plans.push_back(make_plan(group, high - low));
        }

        queue_.erase(std::remove_if(queue_.begin(), queue_.end(),
                                    [&taken](const Entry& e) { return taken.count(e.player_id) > 0; }),
                     queue_.end());
        return plans;
    }

private:
    struct Entry {
        std::uint32_t player_id;
        int waited_steps;
    };

    // Splits a group into two teams with a snake draft: 1-4 vs 2-3, and so on.
    MatchPlan make_plan(std::vector<Entry> group, double spread) {
        std::sort(group.begin(), group.end(), [this](const Entry& a, const Entry& b) {
            return players_.get(a.player_id).rating > players_.get(b.player_id).rating;
        });
        MatchPlan plan;
        plan.match_id = next_match_id_++;
        plan.rating_spread = spread;
        for (std::size_t i = 0; i < group.size(); ++i) {
            bool to_a = (i % 4 == 0) || (i % 4 == 3);
            (to_a ? plan.team_a : plan.team_b).push_back(group[i].player_id);
            plan.ratings[group[i].player_id] = players_.get(group[i].player_id).rating;
        }
        return plan;
    }

    PlayerRegistry& players_;
    std::size_t match_size_;
    std::deque<Entry> queue_;
    std::uint32_t next_match_id_ = 1;
};

// -----------------------------------------------------------------------------
// Game simulation
// -----------------------------------------------------------------------------

struct Vec2 {
    double x = 0.0;
    double y = 0.0;

    Vec2 operator+(const Vec2& other) const { return {x + other.x, y + other.y}; }
    Vec2 operator-(const Vec2& other) const { return {x - other.x, y - other.y}; }
    Vec2 operator*(double scale) const { return {x * scale, y * scale}; }

    double length() const { return std::sqrt(x * x + y * y); }
};

struct Avatar {
    std::uint32_t player_id = 0;
    int team = 0;  // 0 = A, 1 = B
    Vec2 position;
    Vec2 velocity;
    double stamina = 100.0;
    double skill = 1.0;  // speed multiplier; stronger players move faster
};

struct CapturePoint {
    std::string name;
    Vec2 position;
    double radius = 6.0;
    double control = 0.0;  // -100 (team B) .. +100 (team A)
};

struct MatchResult {
    std::uint32_t match_id = 0;
    int score_a = 0;
    int score_b = 0;
    int ticks = 0;
    std::vector<std::uint32_t> team_a;
    std::vector<std::uint32_t> team_b;
    std::map<std::uint32_t, double> rating_change;

    int winner() const { return score_a == score_b ? -1 : (score_a > score_b ? 0 : 1); }
};

class Room {
public:
    static constexpr double kArenaSize = 60.0;
    static constexpr double kMaxSpeed = 7.0;

    Room(const MatchPlan& plan, int tick_rate, std::mt19937& rng)
        : plan_(plan), tick_rate_(tick_rate), rng_(rng) {
        spawn_team(plan.team_a, 0, -20.0);
        spawn_team(plan.team_b, 1, 20.0);
        points_.push_back({"alpha", {-15.0, 0.0}});
        points_.push_back({"bravo", {0.0, 0.0}});
        points_.push_back({"charlie", {15.0, 0.0}});
    }

    std::uint32_t id() const { return plan_.match_id; }

    // Generates one input packet per avatar, decodes it again as the server
    // would after receiving it from the network, and advances the world.
    void tick() {
        ++tick_;
        std::uniform_int_distribution<int> axis(-100, 100);
        std::uniform_int_distribution<int> sprint(0, 9);
        for (Avatar& avatar : avatars_) {
            InputFrame frame;
            frame.player_id = avatar.player_id;
            frame.tick = static_cast<std::uint32_t>(tick_);
            frame.move_x = static_cast<std::int16_t>(steer(avatar).x * 60.0 + axis(rng_) * 0.4);
            frame.move_y = static_cast<std::int16_t>(steer(avatar).y * 60.0 + axis(rng_) * 0.4);
            frame.buttons = sprint(rng_) == 0 ? 1 : 0;
            apply(decode_input(encode(frame)));
            ++packets_;
        }
        update_points();
        if (tick_ % tick_rate_ == 0) {
            score_second();
        }
    }

    MatchResult result() const {
        MatchResult r;
        r.match_id = plan_.match_id;
        r.score_a = score_a_;
        r.score_b = score_b_;
        r.ticks = tick_;
        r.team_a = plan_.team_a;
        r.team_b = plan_.team_b;
        return r;
    }

    std::uint64_t packets() const { return packets_; }

    std::string scoreline() const {
        std::ostringstream out;
        out << "match " << plan_.match_id << ": " << score_a_ << " - " << score_b_ << " (";
        std::vector<std::string> owners;
        for (const CapturePoint& p : points_) {
            owners.push_back(p.name + "=" + owner_label(p));
        }
        out << join(owners, ", ") << ")";
        return out.str();
    }

private:
    void spawn_team(const std::vector<std::uint32_t>& ids, int team, double x) {
        double y = -static_cast<double>(ids.size() - 1) * 3.0;
        std::uniform_real_distribution<double> form(0.92, 1.08);  // how well each player plays today
        for (std::uint32_t id : ids) {
            Avatar avatar;
            avatar.player_id = id;
            avatar.team = team;
            avatar.position = {x, y};
            auto rating = plan_.ratings.find(id);
            double base = rating == plan_.ratings.end() ? 1500.0 : rating->second;
            avatar.skill = std::clamp(0.8 + (base - 1100.0) / 800.0 * 0.4, 0.75, 1.25) * form(rng_);
            avatars_.push_back(avatar);
            y += 6.0;
        }
    }

    // Each avatar heads for the nearest capture point its team does not hold.
    Vec2 steer(const Avatar& avatar) const {
        const CapturePoint* target = nullptr;
        double best = 1e9;
        for (const CapturePoint& p : points_) {
            bool held = avatar.team == 0 ? p.control >= 100.0 : p.control <= -100.0;
            double distance = (p.position - avatar.position).length();
            if (!held && distance < best) {
                best = distance;
                target = &p;
            }
        }
        if (target == nullptr) {
            return {0.0, 0.0};
        }
        Vec2 direction = target->position - avatar.position;
        double len = direction.length();
        return len < 0.001 ? Vec2{0.0, 0.0} : direction * (1.0 / len);
    }

    void apply(const InputFrame& frame) {
        Avatar* avatar = find_avatar(frame.player_id);
        if (avatar == nullptr) {
            return;
        }
        double dt = 1.0 / tick_rate_;
        Vec2 wish{frame.move_x / 100.0, frame.move_y / 100.0};
        bool sprinting = (frame.buttons & 1u) && avatar->stamina > 10.0;
        double speed = kMaxSpeed * avatar->skill * (sprinting ? 1.6 : 1.0);
        avatar->velocity = avatar->velocity * 0.8 + wish * (speed * 0.2);
        avatar->position = avatar->position + avatar->velocity * dt;
        avatar->position.x = std::clamp(avatar->position.x, -kArenaSize / 2, kArenaSize / 2);
        avatar->position.y = std::clamp(avatar->position.y, -kArenaSize / 2, kArenaSize / 2);
        avatar->stamina = std::clamp(avatar->stamina + (sprinting ? -2.0 : 0.5), 0.0, 100.0);
    }

    Avatar* find_avatar(std::uint32_t player_id) {
        for (Avatar& avatar : avatars_) {
            if (avatar.player_id == player_id) {
                return &avatar;
            }
        }
        return nullptr;
    }

    void update_points() {
        for (CapturePoint& p : points_) {
            // Control moves toward the side with more combined skill on the point,
            // so a 2-vs-2 standoff is won by the stronger pair.
            double strength_a = 0.0;
            double strength_b = 0.0;
            for (const Avatar& avatar : avatars_) {
                if ((avatar.position - p.position).length() <= p.radius) {
                    (avatar.team == 0 ? strength_a : strength_b) += avatar.skill;
                }
            }
            double push = (strength_a - strength_b) * 4.0 / tick_rate_ * 10.0;
            p.control = std::clamp(p.control + push, -100.0, 100.0);
        }
    }

    void score_second() {
        for (const CapturePoint& p : points_) {
            if (p.control >= 100.0) {
                ++score_a_;
            } else if (p.control <= -100.0) {
                ++score_b_;
            }
        }
    }

    static std::string owner_label(const CapturePoint& p) {
        if (p.control >= 100.0) return "A";
        if (p.control <= -100.0) return "B";
        return "contested";
    }

    MatchPlan plan_;
    int tick_rate_;
    std::mt19937& rng_;
    std::vector<Avatar> avatars_;
    std::vector<CapturePoint> points_;
    int tick_ = 0;
    int score_a_ = 0;
    int score_b_ = 0;
    std::uint64_t packets_ = 0;
};

// -----------------------------------------------------------------------------
// Metrics
// -----------------------------------------------------------------------------

class Histogram {
public:
    void record(double value) { samples_.push_back(value); }

    double percentile(double p) const {
        if (samples_.empty()) {
            return 0.0;
        }
        std::vector<double> sorted = samples_;
        std::sort(sorted.begin(), sorted.end());
        double rank = (p / 100.0) * static_cast<double>(sorted.size() - 1);
        std::size_t low = static_cast<std::size_t>(std::floor(rank));
        std::size_t high = static_cast<std::size_t>(std::ceil(rank));
        double fraction = rank - static_cast<double>(low);
        return sorted[low] + (sorted[high] - sorted[low]) * fraction;
    }

    double mean() const {
        if (samples_.empty()) {
            return 0.0;
        }
        return std::accumulate(samples_.begin(), samples_.end(), 0.0) / static_cast<double>(samples_.size());
    }

    std::size_t count() const { return samples_.size(); }

private:
    std::vector<double> samples_;
};

class Metrics {
public:
    void increment(const std::string& name, std::uint64_t by = 1) { counters_[name] += by; }
    std::uint64_t counter(const std::string& name) const {
        auto it = counters_.find(name);
        return it == counters_.end() ? 0 : it->second;
    }
    Histogram& histogram(const std::string& name) { return histograms_[name]; }

    void print() const {
        for (const auto& entry : counters_) {
            LOG_INFO << "metric " << entry.first << "=" << entry.second;
        }
        for (const auto& entry : histograms_) {
            const Histogram& h = entry.second;
            LOG_INFO << "metric " << entry.first << " p50=" << format_duration_ms(h.percentile(50))
                     << " p95=" << format_duration_ms(h.percentile(95))
                     << " p99=" << format_duration_ms(h.percentile(99)) << " n=" << h.count();
        }
    }

private:
    std::map<std::string, std::uint64_t> counters_;
    std::map<std::string, Histogram> histograms_;
};

// Measures how long a scope takes and records it into a histogram.
class ScopedTimer {
public:
    explicit ScopedTimer(Histogram& histogram)
        : histogram_(histogram), start_(std::chrono::steady_clock::now()) {}
    ~ScopedTimer() {
        auto elapsed = std::chrono::steady_clock::now() - start_;
        histogram_.record(std::chrono::duration<double, std::milli>(elapsed).count());
    }

private:
    Histogram& histogram_;
    std::chrono::steady_clock::time_point start_;
};

// -----------------------------------------------------------------------------
// Match server
// -----------------------------------------------------------------------------

class MatchServer {
public:
    explicit MatchServer(Config& config)
        : config_(config),
          pool_(&config, static_cast<std::size_t>(config.pool_size)),
          matchmaker_(players_, config.match_size),
          rng_(config.seed) {}

    int run() {
        boot();
        connect_players();
        run_matchmaking();
        play_matches();
        apply_ratings();
        persist_results();
        report();
        return 0;
    }

private:
    void boot() {
        if (config_.verbose) {
            Logger::instance().set_level(Level::Debug);
        }
        LOG_INFO << "config: " << config_.summary();
        LOG_INFO << "tick budget " << format_fixed(1000.0 / config_.tick_rate, 1) << "ms, "
                 << config_.match_seconds * config_.tick_rate << " ticks per match";
        net_trace("listening on 0.0.0.0:7777 (udp), 0.0.0.0:7778 (tcp)");
    }

    // Simulates players connecting: each sends a join packet over the wire.
    void connect_players() {
        static const std::array<const char*, 16> adjectives = {
            "swift", "quiet", "bold", "lucky", "brave", "rapid", "clever", "steady",
            "fierce", "calm", "sharp", "nimble", "grim", "bright", "silent", "wild"};
        static const std::array<const char*, 16> animals = {
            "falcon", "otter", "lynx", "wolf", "heron", "tiger", "fox", "badger",
            "raven", "cobra", "panda", "shark", "eagle", "moose", "viper", "hawk"};
        std::normal_distribution<double> skill(1500.0, 180.0);
        std::uniform_int_distribution<int> ping(18, 95);
        std::mt19937 net_rng(config_.seed + 1);  // peer addresses; kept apart from the game's rng
        std::uniform_int_distribution<int> octet(2, 254);
        std::uniform_int_distribution<int> port(49152, 65535);
        const int soft_ping_limit = 85;

        for (int i = 0; i < config_.max_players; ++i) {
            int fd = 17 + i;
            std::ostringstream peer;
            peer << "10." << octet(net_rng) << "." << octet(net_rng) << "." << octet(net_rng) << ":" << port(net_rng);
            net_trace("accept fd=" + std::to_string(fd) + " peer=" + peer.str());

            JoinRequest request;
            request.player_id = static_cast<std::uint32_t>(9900 + i);
            request.name = std::string(adjectives[static_cast<std::size_t>(i) % adjectives.size()]) + "_" +
                           animals[static_cast<std::size_t>(i / 4) % animals.size()];
            request.region = config_.region;

            JoinRequest received = decode_join(encode(request));
            metrics_.increment("packets.join");

            Player player;
            player.id = received.player_id;
            player.name = received.name;
            player.region = received.region;
            player.rating = std::round(skill(rng_));
            player.ping_ms = ping(rng_);
            player.connected = true;
            players_.add(player);
            matchmaker_.enqueue(player.id);
            metrics_.histogram("player.ping").record(player.ping_ms);

            LOG_INFO << "player " << player.id << " (" << player.name << ") joined, rating "
                     << format_fixed(player.rating, 0) << ", ping " << player.ping_ms << "ms";
            if (player.ping_ms > soft_ping_limit) {
                LOG_WARNING << "player " << player.id << " ping " << player.ping_ms << "ms over soft limit "
                            << soft_ping_limit << "ms, expect rubber-banding";
            }
            if (fd % 11 == 0) {
                net_trace("fd=" + std::to_string(fd) + " handshake retry 1/3 (no ack in 250ms)");
            }
        }
        LOG_INFO << players_.size() << " players connected, avg rating " << format_fixed(players_.average_rating(), 0);
    }

    void run_matchmaking() {
        int pass = 0;
        while (matchmaker_.waiting() >= static_cast<std::size_t>(config_.match_size) && pass < 50) {
            ++pass;
            std::vector<MatchPlan> formed = matchmaker_.step();
            if (formed.empty()) {
                LOG_WARNING << "matchmaker pass " << pass << ": no group within band, "
                            << matchmaker_.waiting() << " queued, widening";
            }
            for (MatchPlan& plan : formed) {
                LOG_DEBUG << "match " << plan.match_id << " formed, spread " << format_fixed(plan.rating_spread, 0);
                metrics_.histogram("match.rating_spread").record(plan.rating_spread);
                plans_.push_back(std::move(plan));
            }
        }
        LOG_INFO << "matchmaker: " << plans_.size() << " matches in " << pass << " passes, "
                 << matchmaker_.waiting() << " left in queue";
    }

    void play_matches() {
        const int ticks = config_.match_seconds * config_.tick_rate;
        for (const MatchPlan& plan : plans_) {
            Room room(plan, config_.tick_rate, rng_);
            for (int t = 0; t < ticks; ++t) {
                ScopedTimer timer(metrics_.histogram("room.tick"));
                room.tick();
            }
            metrics_.increment("packets.input", room.packets());
            metrics_.increment("matches.played");
            MatchResult result = room.result();
            LOG_INFO << room.scoreline();
            int margin = std::abs(result.score_a - result.score_b);
            if (margin > 20) {
                LOG_WARNING << "match " << result.match_id << " one-sided (margin " << margin
                            << "), check team balance";
            }
            results_.push_back(std::move(result));
        }
    }

    void apply_ratings() {
        EloRating elo;
        for (MatchResult& result : results_) {
            int winner = result.winner();
            if (winner < 0) {
                metrics_.increment("matches.draw");
                continue;
            }
            double rating_a = team_rating(result.team_a);
            double rating_b = team_rating(result.team_b);
            double change_a = elo.delta(rating_a, rating_b, winner == 0);
            for (std::uint32_t id : result.team_a) {
                adjust(id, change_a, winner == 0, result);
            }
            for (std::uint32_t id : result.team_b) {
                adjust(id, -change_a, winner == 1, result);
            }
        }
        LOG_INFO << "ratings updated, avg " << format_fixed(players_.average_rating(), 0);
    }

    // Saves every match and each player's rating change.
    void persist_results() {
        LOG_INFO << "persisting " << results_.size() << " results";
        for (const MatchResult& result : results_) {
            ScopedTimer timer(metrics_.histogram("store.save"));
            ConnectionLease connection(pool_);
            Row match_row{{"match_id", std::to_string(result.match_id)},
                          {"score_a", std::to_string(result.score_a)},
                          {"score_b", std::to_string(result.score_b)},
                          {"ticks", std::to_string(result.ticks)},
                          {"region", config_.region}};
            config_.db->insert(connection->session, "matches", match_row);
            for (const auto& change : result.rating_change) {
                Row rating_row{{"match_id", std::to_string(result.match_id)},
                               {"player_id", std::to_string(change.first)},
                               {"delta", format_fixed(change.second, 1)}};
                config_.db->insert(connection->session, "rating_changes", rating_row);
            }
            metrics_.increment("store.matches_saved");
        }
        LOG_INFO << "saved " << config_.db->count("matches") << " matches (" << pool_.stats() << ")";
    }

    void report() {
        LOG_INFO << "done: " << metrics_.counter("matches.played") << " matches, "
                 << metrics_.counter("packets.input") << " input packets";
        metrics_.print();
        print_leaderboard(5);
    }

    void print_leaderboard(std::size_t top) {
        std::vector<const Player*> ranked;
        for (std::uint32_t id : players_.ids()) {
            ranked.push_back(&players_.get(id));
        }
        std::sort(ranked.begin(), ranked.end(),
                  [](const Player* a, const Player* b) { return a->rating > b->rating; });
        for (std::size_t i = 0; i < std::min(top, ranked.size()); ++i) {
            const Player* p = ranked[i];
            LOG_INFO << "#" << i + 1 << " " << p->name << " " << format_fixed(p->rating, 0) << " ("
                     << p->wins << "W " << p->losses << "L)";
        }
    }

    double team_rating(const std::vector<std::uint32_t>& team) const {
        double total = 0.0;
        for (std::uint32_t id : team) {
            total += players_.get(id).rating;
        }
        return team.empty() ? 0.0 : total / static_cast<double>(team.size());
    }

    void adjust(std::uint32_t id, double change, bool won, MatchResult& result) {
        Player& player = players_.get(id);
        player.rating += change;
        (won ? player.wins : player.losses) += 1;
        result.rating_change[id] = change;
    }

    Config& config_;
    ConnectionPool pool_;
    PlayerRegistry players_;
    Matchmaker matchmaker_;
    std::mt19937 rng_;
    Metrics metrics_;
    std::vector<MatchPlan> plans_;
    std::vector<MatchResult> results_;
};

}  // namespace match

// -----------------------------------------------------------------------------
// Entry point
// -----------------------------------------------------------------------------

namespace {

void print_usage() {
    std::cout << "usage: match_server [--players=N] [--match-size=N] [--tick-rate=N] [--seconds=N]\n"
                 "                    [--pool=N] [--seed=N] [--region=NAME] [--verbose]\n"
                 "environment: DB_URL (required), MATCH_REGION, MATCH_POOL_SIZE\n";
}

}  // namespace

int main(int argc, char** argv) {
    roota::install_crash_handler("logs");

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--help" || arg == "-h") {
            print_usage();
            return 0;
        }
    }

    LOG_INFO << "match-server 4.8.1 (built " << __DATE__ << " " << __TIME__ << ")";

    match::Config config;
    try {
        config.apply_args(argc, argv);
        config.init();
        config.validate();
    } catch (const std::exception& error) {
        LOG_ERROR << error.what();
        print_usage();
        return 2;
    }

    match::MatchServer server(config);
    try {
        return server.run();
    } catch (const std::exception& error) {
        LOG_ERROR << "fatal: " << error.what();
        return 1;
    }
}
