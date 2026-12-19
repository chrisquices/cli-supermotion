#include "runtime.hpp"
#include <cmath>
#include <iomanip>
#include <map>
#include <set>
#include <sstream>

using std::to_string;

struct Model {
    const char *name;
    const char *id;
    const char *label;
    bool doubleOnly;
    const char *purpose;
};

static constexpr Model models[] = {
    {"auto", "prob-4", "Auto", false, "Automatically improve everyday footage."},
    {"natural-realistic", "pnat-1", "Natural & Realistic", true, "Keep live action and skin textures looking natural."},
    {"face-recovery", "iris-2", "Face Recovery", false, "Recover facial detail in close-ups and interviews."},
    {"footage-restoration", "amq-13", "Footage Restoration", false, "Clean up old or heavily compressed recordings."},
    {"animation", "ganim-1", "Animation", true, "Sharpen lines in anime and cartoons."}
};

static constexpr char version[] = "supermotion 2.0";

static void showHelp() {
    std::cout << R"(SuperMotion   •   macOS 15+ on Apple silicon

Usage
  supermotion INPUT OUTPUT [options]

Use local files. The output must be a new .mp4, .mov or .mkv file.

Options
  -h, --help     Show this help and exit.
  --model NAME   Choose a mode below. Omit to skip enhancement.
                 Use a name like "Face Recovery" or face-recovery.
  --width PX     Output width in pixels, from 1 to 100000.
  --height PX    Output height in pixels, from 1 to 100000.
                 One dimension keeps the aspect ratio. Two set the exact size.
                 Omit both to keep the source size. Use even sizes for MP4/MKV.
  --fps RATE     1 to 240 fps, e.g. 60, 29.97 or 60000/1001. Default is the
                 source rate. Higher rates interpolate, lower rates drop frames.
  --stabilize    Reduce camera shake. Takes no value. Off by default.
  --noise 0-100  Add noise before enhancement. Default 0.
  --grain 0-100  Add Gaussian grain. Default 0.

Enhancement modes
)";
    for (const auto &model : models)
        std::cout << "  " << std::left << std::setw(22) << model.label << model.purpose << '\n';
    std::cout << R"(
Examples
  supermotion input.mp4 output.mp4 --model auto --height 1080 --fps 60
  supermotion vertical.mp4 portrait.mp4 --model auto --width 1080 --fps 60
  supermotion input.mp4 smooth.mp4 --fps 60
  supermotion input.mp4 restored.mov --model footage-restoration --stabilize --grain 8

Other commands
  supermotion self-test    Render test frames and verify the license.
  supermotion --version    Show the version.
)";
}

static double number(const string &text, bool decimal = true) {
    if (text.empty() || text.size() > 16 ||
        text.find_first_not_of(decimal ? "0123456789." : "0123456789") != string::npos) return -1;
    char *end;
    double n = std::strtod(text.c_str(), &end);
    return *end || n > INT_MAX ? -1 : n;
}

static double rateValue(const string &text, char delimiter = '/') {
    const auto split = text.find(delimiter);
    if (split == string::npos) return number(text);
    double bottom = number(text.substr(split + 1), false);
    return bottom > 0 ? number(text.substr(0, split), false) / bottom : -1;
}

struct Job {
    const Model *model = nullptr;
    string input, output, ext, fps;
    int width = 0, height = 0;
    double noise = 0, grain = 0;
    bool stabilize = false;
};

struct UnknownOption : runtime_error {
    using runtime_error::runtime_error;
};

static Job parse(const Args &args) {
    Job job;
    Args files;
    bool options = true;
    std::set<string> seen;
    for (size_t i = 0; i < args.size(); ++i) {
        const auto &arg = args[i];
        if (!options || arg.empty() || arg.front() != '-') {
            files.push_back(arg);
            continue;
        }
        if (arg == "--") {
            options = false;
            continue;
        }
        if (!seen.insert(arg).second) throw runtime_error("Repeated option " + arg);
        if (arg == "--stabilize") {
            job.stabilize = true;
            continue;
        }
        if (arg != "--model" && arg != "--width" && arg != "--height" &&
            arg != "--fps" && arg != "--noise" && arg != "--grain")
            throw UnknownOption("Unknown option '" + arg + "'. Run --help for usage.");
        if (++i == args.size()) throw runtime_error("Missing value for " + arg);
        const auto &value = args[i];
        if (arg == "--model") {
            for (const auto &model : models)
                if (value == model.name || value == model.label) job.model = &model;
            if (!job.model) throw runtime_error("Unknown enhancement mode. See --help.");
        } else if (arg == "--width" || arg == "--height") {
            double px = number(value, false);
            if (px < 1 || px > 100000) throw runtime_error(arg + " requires a positive pixel count up to 100000.");
            (arg == "--width" ? job.width : job.height) = int(px);
        } else if (arg == "--fps") {
            if (rateValue(value) < 1 || rateValue(value) > 240)
                throw runtime_error("Use a frame rate from 1 to 240, such as 60 or 60000/1001.");
            job.fps = value;
        } else {
            double amount = number(value);
            if (amount < 0 || amount > 100) throw runtime_error(arg + " must be between 0 and 100.");
            (arg == "--noise" ? job.noise : job.grain) = amount;
        }
    }
    if (files.size() != 2 || files[0].empty() || files[1].empty())
        throw runtime_error("Supply INPUT and OUTPUT. See --help.");
    job.input = fs::absolute(files[0]).string();
    job.output = fs::absolute(files[1]).string();
    if (!fs::is_regular_file(job.input)) throw runtime_error("Input must be a local file: " + files[0]);
    if (fs::symlink_status(job.output).type() != fs::file_type::not_found)
        throw runtime_error("Output already exists: " + job.output);
    job.ext = fs::path(job.output).extension().string();
    for (char &c : job.ext) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    if (job.ext != ".mp4" && job.ext != ".mov" && job.ext != ".mkv")
        throw runtime_error("Use an .mp4, .mov or .mkv output.");
    return job;
}

struct Media {
    int width = 0, height = 0;
    double sar = 1, fps = 0, duration = 0;
    bool hdr = false;
    Args audio;
};

static Media inspect(Runtime &rt, const string &input) {
    Media info;
    double fallback = 0;
    int result = rt.run("ffprobe", {"-v","error","-protocol_whitelist","file","-show_entries",
        "stream=codec_type,codec_name,width,height,sample_aspect_ratio,duration,avg_frame_rate,r_frame_rate,"
        "color_transfer:stream_side_data=rotation:stream_disposition=attached_pic:format=duration",
        "-of","compact=p=0",input}, [&](const string &line) {
        std::istringstream row(line);
        std::map<string,string> fields;
        string field;
        while (std::getline(row,field,'|')) {
            auto split = field.find('=');
            if (split == string::npos) continue;
            auto prefix = field.rfind(':',split);
            fields[field.substr(prefix+1,split-prefix-1)] = field.substr(split+1);
        }
        double seconds = std::atof(fields["duration"].c_str());
        if (!std::isfinite(seconds) || seconds < 0 || seconds > 1e10) seconds = 0;
        if (fields["codec_type"] == "audio") info.audio.push_back(fields["codec_name"]);
        else if (fields["codec_type"] == "video" && fields["attached_pic"] != "1" && !info.width) {
            info.width = std::atoi(fields["width"].c_str());
            info.height = std::atoi(fields["height"].c_str());
            info.sar = rateValue(fields["sample_aspect_ratio"], ':');
            if (info.sar <= 0) info.sar = 1;
            // FFmpeg autorotates phone videos before passing frames to the filters.
            if (std::abs(std::atoi(fields["rotation"].c_str()) % 180) == 90) {
                std::swap(info.width, info.height);
                info.sar = 1 / info.sar;
            }
            info.fps = rateValue(fields["avg_frame_rate"]);
            if (info.fps <= 0) info.fps = rateValue(fields["r_frame_rate"]);
            info.duration = seconds;
            info.hdr = fields["color_transfer"] == "smpte2084" || fields["color_transfer"] == "arib-std-b67";
        } else if (fields["codec_type"].empty() && seconds > 0) fallback = seconds;
    });
    if (result || info.width < 1 || info.height < 1) throw runtime_error("Cannot read a video stream from " + input);
    if (!info.duration) info.duration = fallback;
    return info;
}

static string frames(const string &fps, double sourceRate) {
    if (fps.empty()) return {};
    if (sourceRate <= 0) throw runtime_error("Cannot determine the source frame rate.");
    double ratio = rateValue(fps) / sourceRate;
    if (std::abs(ratio - 1) < 1e-7) return {};
    if (ratio < 1) return "fps=" + fps;
    bool exact = false;
    for (int factor : {2, 4, 8}) if (std::abs(ratio - factor) < 1e-7) exact = true;
    return string("tvai_fi=model=") + (exact ? "apo-8" : "apf-2") + ":fps=" + fps + ":download=0";
}

static string enhancement(const Job &job, int width, int height) {
    string filter = string("tvai_up=model=") + job.model->id + ":download=0";
    // Two modes always use 2x. The others select a scale from the target size.
    filter += job.model->doubleOnly ? ":scale=2" : ":scale=0:w=" + to_string(width) + ":h=" + to_string(height);
    if (string(job.model->name) == "auto") filter += ":estimate=8";
    if (job.noise) filter += ":prenoise=" + to_string(job.noise / 1000);
    // A grain size of zero disables grain even when an amount is supplied.
    if (job.grain) filter += ":grain=" + to_string(job.grain / 100) + ":gsize=1:parameters=grain_type=gaussian";
    return filter;
}

static int evenPixels(double pixels) {
    if (!(pixels > 0 && pixels <= 100000)) throw runtime_error("Calculated frame size is out of range.");
    return std::max(2, int(std::round(pixels / 2)) * 2);
}

static string videoFilters(const Job &job, const Media &info, const string &rate) {
    const bool resize = job.width || job.height;
    int width = info.width, height = info.height;
    if (resize) {
        double aspect = info.width * info.sar / info.height;
        width = job.width ? job.width : evenPixels(job.height * aspect);
        height = job.height ? job.height : evenPixels(job.width / aspect);
        if (job.ext != ".mov" && (width % 2 || height % 2))
            throw runtime_error("Use even dimensions for MP4 or MKV, or use .mov for odd dimensions.");
    }
    Args filters;
    if (rate.rfind("tvai_fi=", 0) == 0) {
        // Interpolation needs future frames at EOF. Trim the lookahead before the
        // expensive enhancement pass, rounding to the closest output frame.
        if (info.duration > 0) filters.push_back("tpad=stop_mode=clone:stop=6");
        filters.push_back(rate);
        if (info.duration > 0) {
            auto count = std::max(1LL, std::llround(info.duration * rateValue(job.fps)));
            filters.push_back("trim=end_frame=" + to_string(count));
        }
    } else if (!rate.empty()) filters.push_back(rate);

    if (job.model) filters.push_back(enhancement(job, width, height));
    else if (job.noise) filters.push_back("noise=alls=" + to_string(job.noise) + ":allf=t+u");

    // Match the requested dimensions after enhancement. Already matching frames pass through.
    if (resize || job.model) filters.push_back("scale=" + to_string(width) + ":" + to_string(height));
    if (resize) filters.push_back("setsar=1");
    if (!resize && job.ext != ".mov" && (width % 2 || height % 2))
        filters.push_back("pad=ceil(iw/2)*2:ceil(ih/2)*2");
    // Without a model FFmpeg can add Gaussian grain directly (no uniform flag).
    if (!job.model && job.grain) filters.push_back("noise=alls=" + to_string(job.grain) + ":allf=t");
    string graph;
    for (const auto &filter : filters) {
        if (!graph.empty()) graph += ',';
        graph += filter;
    }
    return graph;
}

static Args encodeOptions(const Job &job, const Media &info) {
    Args opts;
    if (job.ext == ".mov")
        opts = {"-c:v","prores_ks","-profile:v","3","-pix_fmt","yuv422p10le"};
    else if (info.hdr)
        opts = {"-c:v","hevc_videotoolbox","-allow_sw","1","-q:v","75","-pix_fmt","p010le","-profile:v","main10","-tag:v","hvc1"};
    else {
        opts = {"-c:v","h264_videotoolbox","-allow_sw","1","-q:v","75","-pix_fmt","yuv420p"};
    }
    if (job.ext != ".mkv") opts.insert(opts.end(), {"-movflags","+faststart"});
    for (size_t i = 0; i < info.audio.size(); ++i) {
        const string &c = info.audio[i];
        bool copy = job.ext == ".mkv" || c == "aac" || c == "alac" || c == "ac3" || c == "eac3" ||
                    c == "mp3" || (job.ext == ".mov" && c.rfind("pcm_",0) == 0);
        const auto spec = ":a:" + std::to_string(i);
        opts.insert(opts.end(), {"-c" + spec, copy ? "copy" : "aac"});
        if (!copy) opts.insert(opts.end(), {"-b" + spec,"192k"});
    }
    return opts;
}

static void render(Runtime &rt, const Workspace &work, const Args &options, bool needsLicense, double duration = 0) {
    const bool progress = isatty(STDERR_FILENO) && duration > 0;
    Args args{"-hide_banner","-nostdin","-nostats","-v","error","-n","-xerror","-abort_on","empty_output"};
    if (progress) args.insert(args.end(), {"-progress","pipe:1"});
    args.insert(args.end(), options.begin(), options.end());
    bool checkout = false, rejected = false;
    const char *failure = "Check the output settings and free disk space, or run 'supermotion self-test'.";
    int result = rt.run("ffmpeg", args, [&](const string &line) {
        if (line.find("License checkout successful") != string::npos) checkout = true;
        if (line.find("License checkout failed") != string::npos) rejected = true;
        if (progress && line.rfind("out_time_us=",0) == 0) {
            double elapsed = std::atof(line.c_str()+12) / 1000000.0;
            std::cerr << "\rProcessing " << int(std::clamp(elapsed / duration * 100, 0.0, 100.0)) << "%  ";
        }
        // Diagnostics may contain private paths, internal identifiers or license details.
        if (line.find("No space left on device") != string::npos)
            failure = "Free up disk space and try again.";
        else if (line.find("Error while opening encoder") != string::npos ||
                 line.find("Cannot create compression session") != string::npos)
            failure = "The video encoder could not start. Check the frame size and output format.";
    }, work.dir);
    if (progress) std::cerr << '\n';
    if (rejected) throw runtime_error("The license was rejected. Check that it covers this Mac.");
    if (result) throw runtime_error("Render failed (exit " + to_string(result) + "). " + failure);
    if (needsLicense && !checkout)
        throw runtime_error("Could not verify the license. No video was saved.");
}

static string stabilize(Runtime &rt, const Workspace &work, const Args &input, double duration = 0) {
    auto pass = input;
    const string common = ":filename=motion.json:download=0";
    pass.insert(pass.end(), {"-map","0:V:0","-vf","tvai_cpe=model=cpe-2" + common,"-an","-f","null","-"});
    render(rt, work, pass, true, duration);
    requireRegularFile(work.dir / "motion.json");
    return "tvai_stb=model=ref-2:full=1" + common;
}

static void convert(Runtime &rt, const Job &job) {
    const fs::path destination(job.output);
    Workspace work(destination.parent_path(), job.ext);
    Media info = inspect(rt, job.input);
    Args opts{"-protocol_whitelist","file","-i",job.input};
    const auto rate = frames(job.fps, info.fps);
    string filter = videoFilters(job, info, rate);
    if (job.stabilize) {
        // The motion file describes the original decoded frames, before interpolation.
        auto correction = stabilize(rt, work, opts, info.duration);
        filter = filter.empty() ? correction : correction + "," + filter;
    }
    opts.insert(opts.end(), {"-map","0:V:0","-map","0:a?"});
    if (!filter.empty()) opts.insert(opts.end(), {"-vf",filter});
    if (!rate.empty()) opts.insert(opts.end(), {"-r",job.fps,"-fps_mode","cfr"});
    else opts.insert(opts.end(), {"-fps_mode","passthrough"});
    auto encoders = encodeOptions(job, info);
    opts.insert(opts.end(), encoders.begin(), encoders.end());
    opts.push_back(work.video.string());
    render(rt, work, opts, job.model || job.stabilize || rate.rfind("tvai_fi=", 0) == 0, info.duration);
    work.publish(destination);
    std::cout << job.output << '\n';
}

static void selfTest(Runtime &rt) {
    Workspace work(rt.root / ".state/tmp");
    const Args sample{"-f","lavfi","-i","testsrc2=size=672x384:rate=24:duration=1"};
    auto check = [&](const string &label, const string &filter) {
        std::cout << label << " ... " << std::flush;
        auto args = sample;
        args.insert(args.end(), {"-vf",filter,"-frames:v","1","-f","null","-"});
        render(rt, work, args, true);
        std::cout << "rendered\n";
    };
    for (const auto &m : models) {
        Job job;
        job.model = &m;
        check(m.label, enhancement(job, 1344, 768));
    }
    check("Frame interpolation (24 to 48 fps)", frames("48", 24));
    check("Frame interpolation (24 to 60 fps)", frames("60", 24));
    check("Stabilization", stabilize(rt, work, sample));
    std::cout << "License verified.\n";
}

int main(int argc, char **argv) {
    try {
        const string command = argc > 1 ? argv[1] : "--help";
        if (argc <= 2 && (command == "help" || command == "--help" || command == "-h")) {
            showHelp();
            return 0;
        }
        if (argc == 2 && (command == "--version" || command == "version")) {
            std::cout << version << '\n';
            return 0;
        }
        std::signal(SIGINT, forwardSignal);
        std::signal(SIGTERM, forwardSignal);
        if (argc == 2 && command == "self-test") {
            Runtime rt;
            selfTest(rt);
        } else {
            auto job = parse(Args(argv+1, argv+argc));
            Runtime rt;
            convert(rt, job);
        }
        return 0;
    } catch (const UnknownOption &err) {
        std::cerr << "Error: " << err.what() << '\n';
        return 2;
    } catch (const std::exception &err) {
        std::cerr << "supermotion: " << err.what() << '\n';
        return interrupted ? 128 + interrupted : 1;
    }
}
