#pragma once
#include "contract.hpp"
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <fcntl.h>
#include <filesystem>
#include <mach-o/dyld.h>
#include <memory>
#include <optional>
#include <poll.h>
#include <set>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
#include <util.h>

extern char **environ;

// Standalone stdio transport. Keep this header identical in the CLIs that use it.
namespace cli_contract::mcp {
using Json = nlohmann::json;
using detail::OptionError;
using std::string;

enum class Access { read, create, edit };
enum class Input { single, records, files, replay };

struct Tool {
    string operation;
    string description;
    Access access;
    Input input = Input::single;
};

struct Endpoint {
    Json definition;
    Json selector;
    Input input;
};

inline Json property(const Json& field) {
    auto type = field.at("type").get<string>();
    if (type == "file-path" || type == "directory-path" || type == "hex-color") type = "string";
    Json schema{{"type", type}};
    if (type == "string") schema["minLength"] = 1;
    for (auto key : {"minimum", "maximum"})
        if (field.contains(key) && field.at(key).is_number()) schema[key] = field.at(key);
    if (field.contains("allowed-values")) schema["enum"] = field.at("allowed-values");
    if (field.contains("allowed-literals"))
        schema = {{"anyOf", Json::array({schema, {{"type","string"},{"enum",field.at("allowed-literals")}}})}};
    schema["description"] = field.at("description");
    return schema;
}

// The tool name selects an operation or a dedicated command. All remaining
// arguments, including conditional requirements, come from the CLI contract.
inline Endpoint endpoint(const string& name, const Tool& tool, const Json& doc) {
    const auto& op = tool.operation;
    const auto& commands = doc.at("commands");
    const bool command = !op.empty() && commands.contains(op);
    Json selector = Json::object(), properties = Json::object(), required = Json::array();
    if (command) selector[op] = true;
    else if (!op.empty()) selector["operation"] = op;

    Json conditions = Json::object();
    bool matched = command || op.empty();
    auto collect = [&](auto& self, const Json& entries, const Json& when) -> void {
        for (const auto& entry : entries) {
            if (entry.contains("name")) {
                const auto key = entry.at("name").get<string>();
                if (selector.contains(key)) continue;
                properties[key] = property(entry);
                if (when.empty()) required.push_back(key);
                else conditions[key].push_back(when);
            } else if (entry.contains("when-operation")) {
                if (entry.at("when-operation") != op) continue;
                matched = true;
                self(self,entry.at("options"),when);
            } else {
                auto test = when;
                for (const auto& item : entry.items()) {
                    if (item.key().compare(0,5,"when-") != 0) continue;
                    const auto key = item.key().substr(5);
                    test["properties"][key] = {{"const",item.value()}};
                    test["required"].push_back(key);
                }
                self(self,entry.at("options"),test);
            }
        }
    };
    collect(collect, (command ? commands.at(op) : doc).at("options"), Json::object());
    if (!matched) throw std::logic_error("Unknown MCP operation: " + op);

    if (tool.input == Input::records || tool.input == Input::files)
        properties["cursor"] = {{"type","string"},{"minLength",1},
            {"description","For the next 25 results repeat this call with result.next_cursor. Omit on the first call."}};
    if (tool.input == Input::replay) {
        properties["record"] = {{"type","object"},{"description","One saved raw JSON result including its result and error fields."}};
        required.push_back("record");
    }
    auto key = op.empty() ? name : name + "_" + op;
    std::replace(key.begin(),key.end(),'-','_');
    const auto description = tool.description.empty() ? doc.at("metadata").at("description").get<string>() : tool.description;
    Json schema{{"type","object"},{"properties",properties},{"required",required},{"additionalProperties",false}};
    for (const auto& item : conditions.items()) {
        Json presence{{"required",Json::array({item.key()})}};
        schema["allOf"].push_back({{"if",{{"anyOf",item.value()}}},{"then",presence},{"else",{{"not",presence}}}});
    }
    Json hints{{"readOnlyHint",tool.access == Access::read},{"destructiveHint",tool.access == Access::edit},{"openWorldHint",false}};
    return {{{"name",key},{"description",description},{"inputSchema",schema},{"annotations",hints}},selector,tool.input};
}

inline Json parseMessage(std::string_view line) {
    if (line.find('\0') != line.npos) return Json::value_t::discarded;
    std::vector<std::set<string>> keys;
    auto check = [&](int depth, Json::parse_event_t event, Json& value) {
        if (depth > 64) throw std::invalid_argument("Request exceeds the nesting limit.");
        if (event == Json::parse_event_t::object_start) keys.emplace_back();
        if (event == Json::parse_event_t::key && !keys.back().insert(value.get<string>()).second)
            throw std::invalid_argument("Duplicate JSON key.");
        if (event == Json::parse_event_t::object_end) keys.pop_back();
        return true;
    };
    return Json::parse(line,check,false);
}

inline Json toolResult(Json body, bool failed) {
    auto text = body.dump(-1,' ',false,Json::error_handler_t::replace);
    return {{"content",Json::array({{{"type","text"},{"text",std::move(text)}}})},
            {"structuredContent",std::move(body)},{"isError",failed}};
}

inline Json failure(const char* id, const string& message) {
    return toolResult({{"result",nullptr},{"error",{{"id",id},{"message",message}}}},true);
}

// Keep only the first page in memory. Scans must see the entire input set exactly once.
struct Results {
    static constexpr size_t limit = 25;
    Json rows = Json::array();
    std::unique_ptr<FILE,decltype(&std::fclose)> extra{nullptr,std::fclose};
    size_t remaining = 0;
    Json options;
    string cursor;
    bool files = false, failed = false;

    void append(Json row) {
        if (!row.contains("result") || !row.contains("error")) throw std::runtime_error("Invalid CLI response.");
        if (!row.at("error").is_null()) failed = true;
        if (rows.size() < limit) return rows.push_back(std::move(row));
        if (!extra) extra.reset(std::tmpfile());
        const auto line = row.dump() + "\n";
        if (!extra || std::fwrite(line.data(),1,line.size(),extra.get()) != line.size())
            throw std::runtime_error("Cannot save the next result page.");
        ++remaining;
    }

    Json page() {
        if (extra && cursor.empty()) {
            if (std::fseek(extra.get(),0,SEEK_SET)) throw std::runtime_error("Cannot open the next result page.");
        } else if (extra) {
            rows = Json::array();
            while (remaining && rows.size() < limit) {
                char* data = nullptr;
                size_t capacity = 0;
                auto size = getline(&data,&capacity,extra.get());
                std::unique_ptr<char,decltype(&std::free)> bytes(data,std::free);
                if (size <= 0) throw std::runtime_error("Cannot read the next result page.");
                rows.push_back(Json::parse(data,data + size));
                --remaining;
            }
        } else if (rows.size() == 1 && (!files || !rows.front().at("error").is_null())) {
            return toolResult(std::move(rows.front()),failed);
        }
        cursor = remaining ? std::to_string(arc4random()) + "-" + std::to_string(arc4random()) : "";
        Json result{{files ? "files" : "records",std::move(rows)},{"next_cursor",remaining ? Json(cursor) : Json(nullptr)}};
        return toolResult({{"result",std::move(result)},{"error",nullptr}},failed);
    }
};

struct Descriptor {
    int fd = -1;
    ~Descriptor() { reset(); }
    void reset(int next = -1) {
        if (fd >= 0) close(fd);
        fd = next;
    }
    Descriptor() = default;
    Descriptor(const Descriptor&) = delete;
    Descriptor& operator=(const Descriptor&) = delete;
};

struct Child {
    pid_t pid = -1;
    Descriptor channel, diagnostics;
    string pending, lines, log;
    bool ready = false;

    ~Child() { stop(); }

    void stop() {
        if (pid <= 0) return;
        channel.reset();
        diagnostics.reset();
        kill(-pid,SIGTERM);
        // Give the CLI a chance to remove unfinished output before forcing teardown.
        for (int i = 0; i < 100; ++i) {
            if (waitpid(pid,nullptr,WNOHANG) == pid) { pid = -1; return; }
            usleep(10000);
        }
        kill(-pid,SIGKILL);
        while (waitpid(pid,nullptr,0) < 0 && errno == EINTR) {}
        pid = -1;
    }

    int reap() {
        int status = 0;
        while (waitpid(pid,&status,0) < 0) {
            if (errno != EINTR) throw std::runtime_error("Cannot wait for the CLI.");
        }
        pid = -1;
        return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
    }

    static void check(int error) {
        if (error) throw std::runtime_error("Cannot launch the local CLI.");
    }

    // The only executable is this binary. Never pass the MCP stream or shell text to a task.
    void start(std::vector<string> words, bool terminal) {
        char path[PATH_MAX];
        uint32_t size = sizeof path;
        check(_NSGetExecutablePath(path,&size));
        words.front() = path;
        std::vector<char*> argv;
        for (auto& word : words) argv.push_back(word.data());
        argv.push_back(nullptr);

        Descriptor other, tty;
        int ends[2];
        check(socketpair(AF_UNIX,SOCK_STREAM,0,ends));
        channel.fd = ends[0];
        other.fd = ends[1];
        check(fcntl(channel.fd,F_SETFL,O_NONBLOCK));
        if (terminal) check(openpty(&diagnostics.fd,&tty.fd,nullptr,nullptr,nullptr));

        posix_spawn_file_actions_t actions;
        posix_spawnattr_t attrs;
        check(posix_spawn_file_actions_init(&actions));
        struct Actions {
            posix_spawn_file_actions_t* p;
            ~Actions() { posix_spawn_file_actions_destroy(p); }
        } cleanup{&actions};
        check(posix_spawnattr_init(&attrs));
        struct Attributes {
            posix_spawnattr_t* p;
            ~Attributes() { posix_spawnattr_destroy(p); }
        } cleanupAttrs{&attrs};
        check(posix_spawnattr_setflags(&attrs,POSIX_SPAWN_SETPGROUP | POSIX_SPAWN_CLOEXEC_DEFAULT));
        check(posix_spawnattr_setpgroup(&attrs,0));
        check(posix_spawn_file_actions_adddup2(&actions,other.fd,STDIN_FILENO));
        check(posix_spawn_file_actions_adddup2(&actions,other.fd,STDOUT_FILENO));
        if (terminal) check(posix_spawn_file_actions_adddup2(&actions,tty.fd,STDERR_FILENO));
        else check(posix_spawn_file_actions_addopen(&actions,STDERR_FILENO,"/dev/null",O_WRONLY,0));
        pid_t started = -1;
        check(posix_spawn(&started,path,&actions,&attrs,argv.data(),environ));
        pid = started;
    }

    void flush(bool warm) {
        if (!pending.empty()) {
            auto count = write(channel.fd,pending.data(),pending.size());
            if (count < 0 && (errno == EINTR || errno == EAGAIN)) return;
            if (count <= 0) throw std::runtime_error("Cannot deliver the task to the CLI.");
            pending.erase(0,count);
        }
        if (!warm && pending.empty()) shutdown(channel.fd,SHUT_WR);
    }
};

struct Call {
    Json id, token;
    Results results;
    int percent = -1;
    bool reused = false;
};

inline volatile std::sig_atomic_t closing = 0;

class Server {
    string name;
    std::vector<Endpoint> endpoints;
    std::optional<int> idle;
    std::optional<Child> child;
    std::optional<Call> call;
    std::optional<Results> pages;
    enum class State { start, initializing, ready } state = State::start;

    static void send(Json message) {
        message["jsonrpc"] = "2.0";
        const auto line = message.dump(-1,' ',false,Json::error_handler_t::replace) + '\n';
        const int destination = STDOUT_FILENO;
        size_t offset = 0;
        while (offset < line.size()) {
            auto count = write(destination,line.data()+offset,line.size()-offset);
            if (count < 0 && errno == EINTR && !closing) continue;
            if (count <= 0) { closing = 1; return; }
            offset += count;
        }
    }

    static void reply(const Json& id, Json result) {
        send({{"id",id},{"result",std::move(result)}});
    }

    static void error(const Json& id, int code, const char* message) {
        send({{"id",id},{"error",{{"code",code},{"message",message}}}});
    }

    void progress(int percent) {
        if (percent <= call->percent) return;
        call->percent = percent;
        if (!call->token.is_null())
            send({{"method","notifications/progress"},
                  {"params",{{"progressToken",call->token},{"progress",percent},{"total",100}}}});
    }

    void finish(int status) {
        auto& results = call->results;
        results.failed |= status != 0;
        if (status && results.rows.empty()) throw std::runtime_error("CLI ended without a result. Check the target before retrying.");
        if (!results.failed) progress(100);
        reply(call->id,results.page());
        if (!results.cursor.empty()) pages.emplace(std::move(results));
        call.reset();
    }

    void startWorker() {
        child.emplace().start({"worker","--worker","true","--idle-timeout-seconds",std::to_string(*idle)},false);
    }

    void requestTask() {
        child->pending = Json{{"id","mcp"},{"options",call->results.options}}.dump() + "\n";
        if (child->pending.size() > 65537) throw OptionError("Worker request exceeds 64 KiB.");
    }

    void start(const Endpoint& tool, Json args, const Json& id, const Json& token) {
        const auto& schema = tool.definition.at("inputSchema");
        for (const auto& pair : args.items())
            if (!schema.at("properties").contains(pair.key())) throw OptionError("Unknown argument: " + pair.key());
        for (const auto& required : schema.at("required"))
            if (!args.contains(required.get<string>())) throw OptionError("Missing argument: " + required.get<string>());
        args.update(tool.selector);
        if (args.contains("cursor")) {
            auto cursor = args.at("cursor");
            args.erase("cursor");
            if (!pages || cursor != pages->cursor || args != pages->options)
                throw OptionError("Repeat the previous call with its next_cursor.");
            reply(id,pages->page());
            if (pages->cursor.empty()) pages.reset();
            return;
        }
        string stream;
        if (tool.input == Input::replay) {
            if (!args.at("record").is_object()) throw OptionError("Expected one raw record.");
            stream = args.at("record").dump() + "\n";
            args.erase("record");
        }
        auto words = detail::task_words(args);
        if (!idle) {
            std::vector<const char*> argv;
            for (auto& word : words) argv.push_back(word.c_str());
            detail::Arguments task(static_cast<int>(argv.size()),argv.data());
            if (Json(task.values) != args) throw OptionError("Use the JSON types declared by the contract.");
            task.validate();
        }
        auto& job = call.emplace();
        job.id = id;
        job.token = token;
        if (tool.input == Input::files && args.at("input").is_string()) {
            std::error_code ec;
            job.results.files = std::filesystem::is_directory(args.at("input").get<string>(),ec);
        }
        job.results.options = std::move(args);
        progress(0);
        if (idle) {
            if (!child) startWorker();
            else {
                job.reused = true;
                requestTask();
            }
        } else {
            child.emplace().start(std::move(words),!token.is_null());
            child->pending = std::move(stream);
            child->flush(false);
        }
    }

    void output(Json row) {
        if (!idle) return call->results.append(std::move(row));
        const bool failed = !row.at("error").is_null();
        auto& data = row.at(failed ? "error" : "result");
        const auto event = data.at("event").get<string>();
        if (!child->ready && event == "ready") {
            child->ready = true;
            return requestTask();
        }
        if (!child->ready || data.at("task_id") != "mcp")
            throw std::runtime_error("Unexpected worker response.");
        call->reused = false;
        if (event == "progress") {
            const auto value = data.at("percent").get<int>();
            if (value < 100) progress(value);
            return;
        }
        if (event == "completed") {
            auto status = data.at("exit_code").get<int>();
            if (*idle == 0 || status == 130) {
                child->reap();
                child.reset();
            }
            return finish(status);
        }
        if (failed && event == "error") {
            data.erase("event");
            data.erase("task_id");
        } else if (!failed && event == "output") {
            auto value = std::move(data.at("data"));
            data = std::move(value);
        } else throw std::runtime_error("Unexpected worker event.");
        call->results.append(std::move(row));
    }

    void receive() {
        char buffer[32768];
        auto n = read(child->channel.fd,buffer,sizeof buffer);
        if (n < 0 && (errno == EINTR || errno == EAGAIN)) return;
        if (n <= 0) {
            const int status = child->reap();
            const bool incomplete = !child->lines.empty();
            child.reset();
            if (!call) return;
            if (incomplete) throw std::runtime_error("CLI returned an incomplete result.");
            if (!idle) return finish(status);
            // An idle worker can exit while its next request is being delivered.
            // Only a clean exit before the first task event is safe to retry.
            if (!status && call->reused) {
                call->reused = false;
                return startWorker();
            }
            throw std::runtime_error("Worker exited without completing the task.");
        }
        auto& lines = child->lines;
        lines.append(buffer,n);
        if (lines.size() > 32*1024*1024) throw std::runtime_error("CLI result exceeds 32 MiB.");
        size_t offset = 0;
        while (offset < lines.size()) {
            auto end = lines.find('\n',offset);
            if (end == string::npos) break;
            if (end == offset + 1 && lines[offset] == '{') {
                // Superlint preserves indentation in redirected reports.
                auto last = lines.find("\n}\n",end);
                if (last == string::npos) break;
                end = last + 2;
            }
            if (!call) throw std::runtime_error("Unexpected CLI output.");
            output(Json::parse(lines.data()+offset,lines.data()+end));
            if (!child) return;
            offset = end + 1;
        }
        lines.erase(0,offset);
    }

    void readProgress() {
        char buffer[4096];
        auto n = read(child->diagnostics.fd,buffer,sizeof buffer);
        if (n < 0 && errno == EINTR) return;
        if (n <= 0) return child->diagnostics.reset();
        auto& log = child->log;
        log.append(buffer,n);
        for (;;) {
            auto end = log.find_first_of("\r\n%");
            if (end == string::npos) break;
            int percent;
            if (log[end] == '%' && std::sscanf(log.c_str(),"Processing %d",&percent) == 1)
                progress(std::clamp(percent,0,99));
            log.erase(0,end+1);
        }
        if (log.size() > 4096) log.clear();
    }

    static bool identifier(const Json& id) {
        return id.is_string() || id.is_number_integer();
    }

    void handle(const Json& request) {
        if (request.is_discarded()) return error(nullptr,-32700,"Parse error.");
        if (!request.is_object() || !request.contains("method") || !request.at("method").is_string() ||
            !request.contains("jsonrpc") || request.at("jsonrpc") != "2.0")
            return error(nullptr,-32600,"Invalid JSON-RPC request.");
        const auto& method = request.at("method");
        const auto params = request.value("params",Json::object());
        if (!request.contains("id")) {
            if (method == "notifications/initialized" && state == State::initializing) state = State::ready;
            if (method == "notifications/cancelled" && call && params.contains("requestId") &&
                params.at("requestId") == call->id) {
                child.reset();
                call.reset();
            }
            return;
        }
        const auto& id = request.at("id");
        if (!identifier(id)) return error(nullptr,-32600,"Invalid request ID.");
        if (!params.is_object()) return error(id,-32602,"Expected an object for params.");
        if (method == "ping") return reply(id,Json::object());
        if (method == "initialize") {
            if (state != State::start) return error(id,-32600,"Already initialized.");
            if (!params.contains("protocolVersion") || !params.at("protocolVersion").is_string())
                return error(id,-32602,"Missing protocol version.");
            auto version = params.at("protocolVersion");
            if (version != "2025-06-18" && version != "2025-03-26" && version != "2024-11-05")
                version = "2025-11-25";
            state = State::initializing;
            return reply(id,{{"protocolVersion",version},{"capabilities",{{"tools",Json::object()}}},
                             {"serverInfo",{{"name",name},{"version","local"}}}});
        }
        if (state != State::ready) return error(id,-32002,"Initialize the server first.");
        if (method == "tools/list") {
            Json tools = Json::array();
            for (auto& entry : endpoints) tools.push_back(entry.definition);
            return reply(id,{{"tools",std::move(tools)}});
        }
        if (method == "resources/list") return reply(id,{{"resources",Json::array()}});
        if (method == "resources/templates/list") return reply(id,{{"resourceTemplates",Json::array()}});
        if (method != "tools/call") return error(id,-32601,"Method not found.");
        auto tool = std::find_if(endpoints.begin(),endpoints.end(),[&](auto& item) {
            return params.contains("name") && params.at("name") == item.definition.at("name");
        });
        if (tool == endpoints.end()) return error(id,-32602,"Unknown tool.");
        if (call) return reply(id,failure("busy",name + " is already processing a call."));
        if (params.contains("arguments") && !params.at("arguments").is_object())
            return error(id,-32602,"Expected an arguments object.");
        Json token = nullptr;
        if (params.contains("_meta") && params.at("_meta").contains("progressToken")) {
            token = params.at("_meta").at("progressToken");
            if (!identifier(token)) return error(id,-32602,"Invalid progress token.");
        }
        try {
            start(*tool,params.value("arguments",Json::object()),id,token);
        } catch (const OptionError& ex) {
            if (call) child.reset();
            call.reset();
            reply(id,failure("invalid-options",ex.what()));
        } catch (const std::exception& ex) {
            child.reset();
            call.reset();
            reply(id,failure("runtime-error",ex.what()));
        }
    }

public:
    Server(const detail::Json& launch, std::initializer_list<Tool> tools) {
        const auto doc = Json::parse(detail::contract_json);
        name = std::filesystem::path(doc.at("commands").at("run").at("command").get<string>()).filename().string();
        if (launch.contains("idle-timeout-seconds")) idle = launch.at("idle-timeout-seconds").get<int>();
        for (const auto& tool : tools) endpoints.push_back(endpoint(name,tool,doc));
    }

    int run() {
        std::signal(SIGPIPE,SIG_IGN);
        for (auto sig : {SIGTERM,SIGINT,SIGHUP}) std::signal(sig,[](int) { closing = 1; });
        string line;
        bool oversized = false;
        while (!closing) {
            pollfd fds[] = {{STDIN_FILENO,POLLIN,0},{-1,POLLIN,0},{-1,POLLIN,0}};
            if (child) {
                fds[1].fd = child->channel.fd;
                if (!child->pending.empty()) fds[1].events |= POLLOUT;
                fds[2].fd = child->diagnostics.fd;
            }
            if (poll(fds,3,500) < 0) {
                if (errno == EINTR) continue;
                return 1;
            }
            try {
                if (fds[2].revents) readProgress();
                if (fds[1].revents & (POLLIN | POLLHUP | POLLERR)) receive();
                else if (fds[1].revents & POLLOUT) child->flush(idle.has_value());
            } catch (const std::exception& ex) {
                child.reset();
                if (call) reply(call->id,failure("runtime-error",ex.what()));
                call.reset();
            }
            if (!fds[0].revents) continue;
            char buffer[8192];
            auto size = read(STDIN_FILENO,buffer,sizeof buffer);
            if (size < 0 && (errno == EINTR || errno == EAGAIN)) continue;
            if (size <= 0) return size < 0 ? 1 : 0;
            for (ssize_t i = 0; i < size && !closing; ++i) {
                if (buffer[i] != '\n') {
                    if (line.size() >= 65536) oversized = true;
                    else line.push_back(buffer[i]);
                    continue;
                }
                try {
                    if (oversized) error(nullptr,-32600,"MCP request exceeds 64 KiB.");
                    else handle(parseMessage(line));
                } catch (const std::invalid_argument& ex) {
                    error(nullptr,-32600,ex.what());
                }
                line.clear();
                oversized = false;
            }
        }
        return 0;
    }
};

inline int serve(const detail::Json& launch, std::initializer_list<Tool> tools) {
    return Server(launch,tools).run();
}
}
