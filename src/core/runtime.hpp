#pragma once

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <iostream>
#include "bundle.hpp"
#include <spawn.h>
#include <stdexcept>
#include <string>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace fs = std::filesystem;
using Args = std::vector<std::string>;
using std::string;
using std::runtime_error;

static volatile sig_atomic_t activeChild = 0, interrupted = 0;

static void forwardSignal(int signo) {
    interrupted = signo;
    if (activeChild > 0) kill(activeChild, signo);
}

static std::vector<char *> pointers(Args &args) {
    std::vector<char *> result;
    for (auto &arg : args) result.push_back(arg.data());
    result.push_back(nullptr);
    return result;
}

static void requireRegularFile(const fs::path &path) {
    if (!fs::is_regular_file(fs::symlink_status(path)))
        throw runtime_error("Missing or linked file: " + path.string());
}

static fs::path enginePath(const fs::path &root) {
    // The engine interprets UTF-8 cache paths as Mac Roman. For non-ASCII folder
    // names use the same directory's macOS volume/file ID, resolved at launch.
    const auto &name = root.native();
    if (std::all_of(name.begin(), name.end(), [](unsigned char c) { return c < 128; })) return root;
    struct stat s{};
    if (stat(root.c_str(), &s) != 0) throw runtime_error(strerror(errno));
    auto alias = fs::path("/.vol") / std::to_string(s.st_dev) / std::to_string(s.st_ino);
    std::error_code ec;
    if (!fs::equivalent(alias, root, ec))
        throw runtime_error("The cache volume does not support file IDs. Use a home directory with an ASCII path.");
    return alias;
}

struct Runtime {
    const fs::path root = runtimeRoot();
    const fs::path models = root / "models";
    const fs::path bin = root / "runtime/bin";
    Args environment;

    Runtime() try {
        for (const auto &d : {models, bin, root / "runtime/Frameworks"}) {
            for (const auto &item : fs::directory_iterator(d)) {
                if (item.is_symlink()) throw runtime_error("Unexpected link in the SuperMotion cache.");
            }
        }
        // Do not inherit the shell's engine, license, loader or library paths.
        const auto base = enginePath(root);
        const auto modelDir = (base / "models").string();
        const auto state = (base / ".state").string();
        environment = {"PATH=/usr/bin:/bin", "LANG=en_US.UTF-8", "HOME=" + state,
                       "CFFIXED_USER_HOME=" + state, "TMPDIR=" + state + "/tmp/",
                       "TVAI_MODEL_DIR=" + modelDir, "TVAI_MODEL_DATA_DIR=" + modelDir};
    } catch (const std::system_error &error) {
        // The original message can include a private resource filename.
        throw runtime_error("Cannot access the SuperMotion cache: " + error.code().message());
    }

    int launch(pid_t *pid, Args &args, const posix_spawn_file_actions_t *actions) {
        posix_spawnattr_t attributes;
        int error = posix_spawnattr_init(&attributes);
        if (error) return error;
#if defined(__x86_64__)
        // A translated terminal can otherwise select OpenVINO instead of the
        // native Apple silicon engine. Keep the Intel engine on Intel hardware.
        int translated = 0;
        size_t length = sizeof(translated);
        if (!error && sysctlbyname("sysctl.proc_translated", &translated, &length, nullptr, 0) == 0 && translated) {
            cpu_type_t native = CPU_TYPE_ARM64;
            size_t count = 0;
            error = posix_spawnattr_setbinpref_np(&attributes, 1, &native, &count);
        }
#endif
        if (!error) error = posix_spawn(pid, args[0].c_str(), actions, &attributes,
                                        pointers(args).data(), pointers(environment).data());
        posix_spawnattr_destroy(&attributes);
        return error;
    }

    // Read the vendor's diagnostics privately. They can include license details.
    template<class Handler>
    int run(const string &tool, Args args, Handler handleLine, const fs::path &cwd = {}) {
        if (interrupted) throw runtime_error("Interrupted.");
        args.insert(args.begin(), (bin / tool).string());
        int channel[2];
        if (pipe(channel)) throw runtime_error(strerror(errno));
        posix_spawn_file_actions_t actions;
        int error = posix_spawn_file_actions_init(&actions);
        const bool initialized = !error;
        if (!error && !cwd.empty()) error = posix_spawn_file_actions_addchdir_np(&actions, cwd.c_str());
        if (!error) error = posix_spawn_file_actions_addclose(&actions, channel[0]);
        if (!error) error = posix_spawn_file_actions_adddup2(&actions, channel[1], STDOUT_FILENO);
        if (!error) error = posix_spawn_file_actions_adddup2(&actions, channel[1], STDERR_FILENO);
        if (!error) error = posix_spawn_file_actions_addclose(&actions, channel[1]);
        pid_t pid = 0;
        if (!error) error = launch(&pid, args, &actions);
        if (initialized) posix_spawn_file_actions_destroy(&actions);
        close(channel[1]);
        if (error) {
            close(channel[0]);
            throw runtime_error("Cannot start " + tool + ": " + strerror(error));
        }
        activeChild = pid;
        if (interrupted) kill(pid, interrupted);
        char chunk[4096];
        string pending;
        for (;;) {
            auto n = read(channel[0], chunk, sizeof(chunk));
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) break;
            pending.append(chunk, size_t(n));
            size_t end;
            while ((end = pending.find('\n')) != string::npos) {
                handleLine(pending.substr(0, end));
                pending.erase(0, end + 1);
            }
        }
        if (!pending.empty()) handleLine(pending);
        close(channel[0]);
        int status = 0;
        while (waitpid(pid, &status, 0) == -1) {
            if (errno == EINTR) continue;
            activeChild = 0;
            throw runtime_error(strerror(errno));
        }
        activeChild = 0;
        if (interrupted) throw runtime_error("Interrupted.");
        return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
    }
};

// Isolate each render, including the two passes that share motion.json.
// A same-directory rename publishes the result atomically after rendering succeeds.
struct Workspace {
    fs::path dir, video;
    explicit Workspace(const fs::path &parent, const string &ext = ".mov") {
        auto pattern = (parent / ".supermotion-XXXXXX").string();
        if (!mkdtemp(pattern.data())) throw runtime_error("Cannot prepare workspace: " + string(strerror(errno)));
        dir = pattern;
        video = dir / ("video" + ext);
    }
    Workspace(const Workspace &) = delete;
    Workspace &operator=(const Workspace &) = delete;

    void publish(const fs::path &dest, bool overwrite) const {
        if (interrupted || !fs::is_regular_file(video) || !fs::file_size(video))
            throw runtime_error("No complete video to save.");
        if (renamex_np(video.c_str(), dest.c_str(), overwrite ? 0 : RENAME_EXCL))
            throw runtime_error("Cannot publish " + dest.string() + ": " + strerror(errno));
    }

    ~Workspace() {
        unlink(video.c_str());
        unlink((dir / "motion.json").c_str());
        rmdir(dir.c_str());
    }
};
