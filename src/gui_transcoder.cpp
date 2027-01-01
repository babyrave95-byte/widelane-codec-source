#include "wlc_transcode.h"
#include "watch_folder.h"
#include "imgui.h"
#include "imgui_impl_sdl2.h"
#include "imgui_impl_opengl3.h"

#include "control.h"
#include "crash_log_ffmpeg.h"
#include "gl_api.h"
#if defined(_WIN32)
#include <windows.h>
#include <shobjidl.h>
#endif

#include <iostream>
#include <vector>
#include <fstream>
#include <list>
#include <string>
#include <filesystem>
#include <functional>
#include <thread>
#include <mutex>
#include <atomic>
#include <chrono>
#include <algorithm>
#include <cstring>
#include <cstdio>

extern "C" {
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libswscale/swscale.h>
#include <libswresample/swresample.h>
#include <libavutil/opt.h>
#include <libavutil/pixdesc.h>
#include <libavutil/channel_layout.h>
}

namespace fs = std::filesystem;

enum class JobStatus {
    Pending,
    Encoding,
    Done,
    Failed
};

struct TranscodeJob {
    std::string input_path;
    std::string output_path;
    std::string filename;
    JobStatus status = JobStatus::Pending;
    float progress = 0.0f;
    std::string info_text = "Waiting in queue...";
    bool has_alpha = false;
    int audio_tracks = 0;
    bool watched = false; // kom från mappbevakningen
};

struct LogoTexture {
    GLuint id = 0;
    int width = 0;
    int height = 0;
};

static std::string build_output_path(const fs::path& input_file, const std::string& custom_out_dir, TargetCodec codec) {
    fs::path out_folder = !custom_out_dir.empty() ? fs::path(custom_out_dir) : input_file.parent_path();
    fs::path out_file = out_folder / (input_file.stem().string() + codec_suffix_and_ext(codec));
    return out_file.string();
}

// Öppnar inbyggd Finder (macOS) eller Explorer (Windows) för att välja en mapp
static std::string open_native_folder_dialog(const std::string& title) {
    std::string result;
#if defined(__APPLE__)
    const std::string cmd = "osascript -e 'POSIX path of (choose folder with prompt \"" + title + "\")' 2>/dev/null";
    FILE* pipe = popen(cmd.c_str(), "r");
    if (pipe) {
        char buffer[1024];
        if (fgets(buffer, sizeof(buffer), pipe) != nullptr) {
            result = buffer;
            while (!result.empty() && (result.back() == '\n' || result.back() == '\r')) {
                result.pop_back();
            }
        }
        pclose(pipe);
    }
#elif defined(_WIN32)
    const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    IFileOpenDialog* dialog = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog)))) {
        DWORD options = 0;
        dialog->GetOptions(&options);
        dialog->SetOptions(options | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
        dialog->SetTitle(std::wstring(title.begin(), title.end()).c_str()); // bara våra egna engelska titlar
        IShellItem* item = nullptr;
        if (SUCCEEDED(dialog->Show(GetActiveWindow())) && SUCCEEDED(dialog->GetResult(&item))) {
            PWSTR path = nullptr;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) {
                const int size = WideCharToMultiByte(CP_UTF8, 0, path, -1, nullptr, 0, nullptr, nullptr);
                if (size > 1) {
                    result.resize(size_t(size));
                    WideCharToMultiByte(CP_UTF8, 0, path, -1, &result[0], size, nullptr, nullptr);
                    result.pop_back(); // avslutande nolla
                }
                CoTaskMemFree(path);
            }
            item->Release();
        }
        dialog->Release();
    }
    if (SUCCEEDED(com)) CoUninitialize();
#endif
    return result;
}

// Laddar loggan med äkta alfakanal orörd för skarp rendering i OpenGL/ImGui
static LogoTexture load_logo_texture(const std::string& path) {
    LogoTexture tex{};
    AVFormatContext* fmt = nullptr;
    if (avformat_open_input(&fmt, path.c_str(), nullptr, nullptr) < 0) return tex;
    if (avformat_find_stream_info(fmt, nullptr) < 0) {
        avformat_close_input(&fmt);
        return tex;
    }

    int stream_idx = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (stream_idx < 0) {
        avformat_close_input(&fmt);
        return tex;
    }

    AVCodecParameters* par = fmt->streams[stream_idx]->codecpar;
    const AVCodec* dec = avcodec_find_decoder(par->codec_id);
    if (!dec) {
        avformat_close_input(&fmt);
        return tex;
    }

    AVCodecContext* ctx = avcodec_alloc_context3(dec);
    avcodec_parameters_to_context(ctx, par);
    if (avcodec_open2(ctx, dec, nullptr) < 0) {
        avcodec_free_context(&ctx);
        avformat_close_input(&fmt);
        return tex;
    }

    AVPacket* pkt = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();
    bool got_frame = false;

    while (av_read_frame(fmt, pkt) >= 0) {
        if (pkt->stream_index == stream_idx) {
            if (avcodec_send_packet(ctx, pkt) >= 0 && avcodec_receive_frame(ctx, frame) >= 0) {
                got_frame = true;
                av_packet_unref(pkt);
                break;
            }
        }
        av_packet_unref(pkt);
    }

    if (got_frame) {
        tex.width = frame->width;
        tex.height = frame->height;
        std::vector<uint8_t> rgba(static_cast<size_t>(tex.width) * tex.height * 4);

        SwsContext* sws = sws_getContext(
            tex.width, tex.height, static_cast<AVPixelFormat>(frame->format),
            tex.width, tex.height, AV_PIX_FMT_RGBA,
            SWS_BICUBIC, nullptr, nullptr, nullptr
        );

        uint8_t* dst[1] = { rgba.data() };
        int stride[1] = { tex.width * 4 };
        sws_scale(sws, frame->data, frame->linesize, 0, tex.height, dst, stride);
        sws_freeContext(sws);

        // Loggan visas cirka 100 punkter hög. Halvera den mjukt (viktat med alfa, så att kanterna
        // inte får ljus kant) tills den är lagom stor, annars blir den taggig på skärmen.
        while (tex.height >= 400) {
            const int w = tex.width / 2, h = tex.height / 2;
            std::vector<uint8_t> half(static_cast<size_t>(w) * h * 4);
            for (int y = 0; y < h; ++y) {
                for (int x = 0; x < w; ++x) {
                    unsigned sum[3] = {}, alpha = 0;
                    for (int k = 0; k < 4; ++k) {
                        const uint8_t* px = &rgba[(static_cast<size_t>(y * 2 + k / 2) * tex.width + x * 2 + k % 2) * 4];
                        for (int c = 0; c < 3; ++c) sum[c] += px[c] * px[3];
                        alpha += px[3];
                    }
                    uint8_t* out = &half[(static_cast<size_t>(y) * w + x) * 4];
                    for (int c = 0; c < 3; ++c) out[c] = static_cast<uint8_t>(alpha ? (sum[c] + alpha / 2) / alpha : 0);
                    out[3] = static_cast<uint8_t>((alpha + 2) / 4);
                }
            }
            rgba.swap(half);
            tex.width = w;
            tex.height = h;
        }

        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        glGenTextures(1, &tex.id);
        glBindTexture(GL_TEXTURE_2D, tex.id);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, tex.width, tex.height, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    }

    av_frame_free(&frame);
    av_packet_free(&pkt);
    avcodec_free_context(&ctx);
    avformat_close_input(&fmt);
    return tex;
}

// ---------- valen, som sparas till nästa gång ----------
static const char* const FORMAT_KEYS[] = {"wlc1", "wlc2", "prores4444", "prores422", "hap", "hapalpha", "h264", "notchlc", "dxv", "dxvalpha", "dxvhq", "dxvhqalpha"};

struct Choices {
    TargetCodec codec = TargetCodec::WLC1;
    int quality = 2;
    std::string output, watch;
    bool watching = false;
};

static Choices load_choices() {
    Choices c;
    std::ifstream in(control::data_path("transcoder.json"));
    const auto j = nlohmann::json::parse(in, nullptr, false);
    if (!j.is_object()) return c;
    auto text = [&](const char* key) { return j.contains(key) && j[key].is_string() ? j[key].get<std::string>() : std::string(); };
    for (int i = 0; i < int(TargetCodec::Count); ++i) if (text("format") == FORMAT_KEYS[i]) c.codec = TargetCodec(i);
    if (j.contains("quality") && j["quality"].is_number_integer()) c.quality = std::clamp(j["quality"].get<int>(), 1, 4);
    c.output = text("output");
    c.watch = text("watch");
    c.watching = !c.watch.empty() && j.contains("watching") && j["watching"] == true;
    return c;
}

static void save_choices(const Choices& c) {
    const nlohmann::json j = {{"format", FORMAT_KEYS[int(c.codec)]}, {"quality", c.quality}, {"output", c.output}, {"watch", c.watch}, {"watching", c.watching}};
    std::ofstream(control::data_path("transcoder.json"), std::ios::trunc) << j.dump(2, ' ', false, nlohmann::json::error_handler_t::replace) << "\n";
}

// Kör ett jobb i kön genom den gemensamma motorn (wlc_transcode.cpp).
static void run_transcode_job(TranscodeJob& job, std::mutex& mtx, TargetCodec target, int wlc_quality,
                              std::atomic<bool>& cancel_flag) {
    TranscodeOptions o;
    {
        std::lock_guard<std::mutex> lock(mtx);
        job.status = JobStatus::Encoding;
        o.input = job.input_path;
        o.output = job.output_path;
    }
    if (job.watched) { // undermapparna från den bevakade mappen skapas vid behov
        std::error_code ec;
        fs::create_directories(fs::path(o.output).parent_path(), ec);
    }
    o.target = target;
    o.wlc1_quality = wlc_quality;
    o.cancel = &cancel_flag;
    o.progress = [&](float fraction, const std::string& text) {
        std::lock_guard<std::mutex> lock(mtx);
        job.progress = fraction;
        job.info_text = text;
    };
    crashlog::info("Converts " + o.input + " to " + o.output);
    const TranscodeResult r = transcode_file(o);
    if (r.ok) crashlog::info("Done: " + r.message); else crashlog::warn("Failed: " + r.message);
    std::lock_guard<std::mutex> lock(mtx);
    job.status = r.ok ? JobStatus::Done : JobStatus::Failed;
    job.progress = r.ok ? 1.0f : 0.0f;
    job.info_text = r.message;
    job.has_alpha = r.has_alpha;
    job.audio_tracks = r.audio_tracks;
}

int main(int argc, char** argv) {
    crashlog::start("WLC Batch Transcoder", WLC_VERSION);
    crashlog::listen_to_ffmpeg();
#if defined(_WIN32)
    SDL_SetHint("SDL_WINDOWS_DPI_SCALING", "1"); // skarp bild och läsbar text på skalade skärmar
#endif
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_TIMER) != 0) {
        std::cerr << "SDL_Init error: " << SDL_GetError() << "\n";
        return 1;
    }

    SDL_EventState(SDL_DROPFILE, SDL_ENABLE);

    const char* glsl_version = "#version 150";
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_FLAGS, SDL_GL_CONTEXT_FORWARD_COMPATIBLE_FLAG);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 2);
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);

    SDL_Window* window = SDL_CreateWindow(
        "WLC Batch Transcoder",
        SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
        920, 640,
        SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI
    );
    SDL_GLContext gl_context = window ? SDL_GL_CreateContext(window) : nullptr;
    if (!gl_context || SDL_GL_MakeCurrent(window, gl_context) != 0 || !load_gl()) {
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "WLC Batch Transcoder", "OpenGL 3.2 is required. Update the graphics driver and try again.", nullptr);
        return 1;
    }
    SDL_GL_SetSwapInterval(0);
    crashlog::info("Graphics: " + std::string(reinterpret_cast<const char*>(glGetString(GL_RENDERER))) + ", OpenGL " + reinterpret_cast<const char*>(glGetString(GL_VERSION)));

    LogoTexture logo;
    // I appen ligger loggan i Resources (macOS) eller bredvid programmet (Windows).
    std::vector<fs::path> logo_paths;
    if (char* base = SDL_GetBasePath()) {
        logo_paths.push_back(fs::path(base) / "Batchlogo.png");
        logo_paths.push_back(fs::path(base) / "../Resources/Batchlogo.png");
        SDL_free(base);
    }
    logo_paths.push_back("Batchlogo.png");
    for (const auto& p : logo_paths) {
        std::error_code ec;
        if (!fs::is_regular_file(p, ec)) continue;
        logo = load_logo_texture(p.string());
        break;
    }

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    io.IniFilename = nullptr; // fönstret har fast layout, så ingen imgui.ini behövs

    ImGui::StyleColorsDark();
    ImGuiStyle& style = ImGui::GetStyle();
    style.WindowRounding = 6.0f;
    style.FrameRounding = 4.0f;
    style.GrabRounding = 4.0f;

    ImGui_ImplSDL2_InitForOpenGL(window, gl_context);
    ImGui_ImplOpenGL3_Init(glsl_version);

    std::list<TranscodeJob> jobs; // list: pågående jobb ligger kvar i minnet när andra läggs till eller tas bort
    std::mutex jobs_mtx;
    std::atomic<bool> is_running{false};
    std::atomic<bool> cancel_requested{false};
    std::thread worker_thread;

    Choices choices = load_choices();
    TargetCodec& selected_codec = choices.codec;
    int& wlc_quality = choices.quality;
    std::string& output_dir_str = choices.output;
    WatchFolder watcher;

    auto refresh_pending_paths = [&]() {
        std::lock_guard<std::mutex> lock(jobs_mtx);
        for (auto& j : jobs) {
            if (j.status == JobStatus::Pending) {
                j.output_path = build_output_path(fs::path(j.input_path), output_dir_str, selected_codec);
            }
        }
    };

    std::function<void(const fs::path&)> add_path_to_queue = [&](const fs::path& p) {
        if (fs::is_directory(p)) {
            for (const auto& entry : fs::recursive_directory_iterator(p)) {
                if (entry.is_regular_file() && is_supported_video_ext(entry.path())) {
                    add_path_to_queue(entry.path());
                }
            }
            return;
        }
        if (!fs::is_regular_file(p)) return;

        TranscodeJob job;
        job.input_path = p.string();
        job.output_path = build_output_path(p, output_dir_str, selected_codec);
        job.filename = p.filename().string();

        std::lock_guard<std::mutex> lock(jobs_mtx);
        jobs.push_back(std::move(job));
    };

    // Filer och mappar som släpps på programmets ikon i Windows
    for (int i = 1; i < argc; ++i) add_path_to_queue(fs::path(argv[i]));

    auto start_queue = [&]() {
        cancel_requested = false;
        is_running = true;
        if (worker_thread.joinable()) worker_thread.join();

        TargetCodec codec_to_run = selected_codec;
        int quality_to_run = wlc_quality;

        worker_thread = std::thread([&, codec_to_run, quality_to_run]() {
            while (!cancel_requested) {
                TranscodeJob* next = nullptr;
                {
                    std::lock_guard<std::mutex> lock(jobs_mtx);
                    for (auto& j : jobs) {
                        if (j.status == JobStatus::Pending) {
                            next = &j;
                            next->status = JobStatus::Encoding; // från och med nu får bara den här tråden röra jobbet
                            break;
                        }
                    }
                }
                if (!next) break;
                run_transcode_job(*next, jobs_mtx, codec_to_run, quality_to_run, cancel_requested);
            }
            is_running = false;
        });
    };

    // Mappbevakningen. Medan den är på är valen låsta, och allt som läggs i kön konverteras direkt.
    auto set_watching = [&](bool on) {
        if (on) {
            if (choices.watch.empty()) throw std::runtime_error("Choose a watch folder in WLC Batch Transcoder first");
            watcher.start({choices.watch, choices.output, choices.codec});
        } else {
            watcher.stop();
            // Det som väntar hittas igen nästa gång bevakningen slås på.
            std::lock_guard<std::mutex> lock(jobs_mtx);
            jobs.remove_if([](const TranscodeJob& j) { return j.watched && j.status == JobStatus::Pending; });
        }
        if (choices.watching != on) {
            choices.watching = on;
            save_choices(choices);
        }
    };
    auto cancel_all = [&]() {
        if (watcher.active()) set_watching(false); // annars skulle nästa fil börja direkt
        if (is_running) cancel_requested = true;
    };
    auto run_watched = [&]() {
        if (!watcher.active()) return;
        bool pending = false;
        {
            const auto found = watcher.take();
            std::lock_guard<std::mutex> lock(jobs_mtx);
            for (const auto& f : found) {
                // En fil som bytts ut eller misslyckats får inte en rad till, utan börjar om på sin gamla.
                auto job = std::find_if(jobs.begin(), jobs.end(), [&](const TranscodeJob& j) { return j.input_path == f.input && j.status != JobStatus::Encoding; });
                if (job == jobs.end()) job = jobs.emplace(jobs.end());
                *job = TranscodeJob{};
                job->input_path = f.input;
                job->output_path = f.output;
                job->filename = fs::path(f.input).filename().string();
                job->watched = true;
            }
            for (const auto& j : jobs) pending = pending || j.status == JobStatus::Pending;
        }
        if (pending && !is_running) start_queue();
    };
    if (choices.watching) set_watching(true);

    // Fjärrstyrning från Bitfocus Companion. Port 4876-4879 används av WLC Player.
    control::Remote remote("WLC Batch Transcoder", 4886, 1);
    auto run_command = [&](const std::string& cmd, const nlohmann::json& args) {
        if (cmd == "start") {
            if (is_running) throw std::runtime_error("The queue is already running");
            bool pending = false;
            {
                std::lock_guard<std::mutex> lock(jobs_mtx);
                for (const auto& j : jobs) pending = pending || j.status == JobStatus::Pending;
            }
            if (!pending) throw std::runtime_error("There are no files waiting in the queue");
            start_queue();
        } else if (cmd == "cancel") {
            if (!is_running) throw std::runtime_error("Nothing is running");
            cancel_all();
        } else if (cmd == "watch") {
            set_watching(control::on_off(args, watcher.active()));
        } else throw std::runtime_error("Unknown command: " + cmd);
    };
    auto remote_state = [&]() {
        std::lock_guard<std::mutex> lock(jobs_mtx);
        int count[4] = {};
        double sum = 0;
        nlohmann::json j = {{"running", is_running.load()}, {"cancelling", is_running && cancel_requested}, {"file", ""}, {"info", ""}, {"progress", 0}};
        for (const auto& job : jobs) {
            ++count[int(job.status)];
            sum += job.status == JobStatus::Done || job.status == JobStatus::Failed ? 1.0 : job.status == JobStatus::Encoding ? double(job.progress) : 0.0;
            if (job.status == JobStatus::Encoding) {
                j["file"] = job.filename;
                j["info"] = job.info_text;
                j["progress"] = int(job.progress * 100.0f);
            }
        }
        j["watching"] = watcher.active();
        j["files"] = jobs.size();
        j["waiting"] = count[int(JobStatus::Pending)];
        j["done"] = count[int(JobStatus::Done)];
        j["failed"] = count[int(JobStatus::Failed)];
        j["total"] = jobs.empty() ? 0 : int(100.0 * sum / double(jobs.size()) + 1e-6);
        return j;
    };
    remote.start();

    bool app_running = true;
    auto last_event = std::chrono::steady_clock::now();
    while (app_running) {
        crashlog::alive();
        crashlog::state("Watch folder", watcher.active() ? choices.watch : "off");
        // Rita bara så ofta som det behövs: programmet kan stå på hela dagen och bevaka en mapp.
        const bool in_use = std::chrono::steady_clock::now() - last_event < std::chrono::seconds(1);
        SDL_WaitEventTimeout(nullptr, in_use ? 15 : 50);
        SDL_Event event;
        while (SDL_PollEvent(&event)) {
            ImGui_ImplSDL2_ProcessEvent(&event);
            last_event = std::chrono::steady_clock::now();
            if (event.type == SDL_QUIT) {
                app_running = false;
            }
            if (event.type == SDL_KEYDOWN && event.key.keysym.sym == SDLK_ESCAPE && is_running.load()) {
                cancel_all();
            }
            if (event.type == SDL_DROPFILE) {
                char* dropped_path = event.drop.file;
                if (dropped_path) {
                    add_path_to_queue(fs::path(dropped_path));
                    SDL_free(dropped_path);
                }
            }
        }

        remote.update(run_command, "cancel");
        run_watched();
        if (remote.due(std::chrono::milliseconds(200))) remote.publish(remote_state());

        ImGui_ImplOpenGL3_NewFrame();
        ImGui_ImplSDL2_NewFrame();
        ImGui::NewFrame();

        ImGui::SetNextWindowPos(ImVec2(0, 0));
        ImGui::SetNextWindowSize(io.DisplaySize);
        ImGui::Begin("Main", nullptr,
            ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
            ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse);

        if (logo.id != 0 && logo.height > 0) {
            float target_h = 100.0f;
            float aspect = static_cast<float>(logo.width) / static_cast<float>(logo.height);
            float logo_w = target_h * aspect;
            ImGui::Image((ImTextureID)(intptr_t)logo.id, ImVec2(logo_w, target_h));
            ImGui::SameLine(0.0f, 16.0f);
            ImGui::BeginGroup();
            ImGui::Dummy(ImVec2(0, 12.0f));
            ImGui::TextColored(ImVec4(0.92f, 0.25f, 0.25f, 1.0f), "WLC BATCH TRANSCODER");
            ImGui::TextDisabled("WLC1 | WLC2 | ProRes | HAP | H.264 | NotchLC | DXV3");
            ImGui::EndGroup();
        } else {
            ImGui::TextColored(ImVec4(0.92f, 0.25f, 0.25f, 1.0f), "WLC BATCH TRANSCODER");
            ImGui::TextDisabled("WLC1 | WLC2 | ProRes | HAP | H.264 | NotchLC | DXV3");
        }

        ImGui::SameLine(ImGui::GetWindowWidth() - 90.0f);
        if (ImGui::SmallButton("Show Log")) crashlog::show();
        if (!crashlog::last_time().empty()) {
            ImGui::PushTextWrapPos(ImGui::GetWindowWidth() - 150.0f);
            ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.35f, 1.0f), "Closed unexpectedly last time, %s", crashlog::last_time().c_str());
            ImGui::PopTextWrapPos();
            ImGui::SameLine(ImGui::GetWindowWidth() - 140.0f);
            if (ImGui::SmallButton("See the log")) { crashlog::show(); crashlog::dismiss(); }
            ImGui::SameLine();
            if (ImGui::SmallButton("X")) crashlog::dismiss();
        }

        ImGui::Spacing();
        ImGui::Separator();
        ImGui::Spacing();

        const bool locked = is_running.load() || watcher.active();
        ImGui::BeginDisabled(locked);

        ImGui::SetNextItemWidth(345.0f);
        const char* codec_labels[] = {
            "WLC1 (.mov - GPU playback, 8-12 bit + Alpha)",
            "WLC2 (.wlc - Lossless)",
            "Apple ProRes 4444 (.mov - Alpha)",
            "Apple ProRes 422 HQ (.mov)",
            "HAP (.mov - GPU DXT1)",
            "HAP Alpha (.mov - GPU DXT5)",
            "H.264 (.mp4 - Delivery, AAC audio)",
            "NotchLC (.mov - Media servers, 12 bit + Alpha)",
            "DXV3 (.mov - Resolume)",
            "DXV3 Alpha (.mov - Resolume)",
            "DXV3 High Quality (.mov - Resolume)",
            "DXV3 High Quality Alpha (.mov - Resolume)",
        };
        int codec_idx = static_cast<int>(selected_codec);
        if (ImGui::Combo("Output Format", &codec_idx, codec_labels, int(TargetCodec::Count))) {
            selected_codec = static_cast<TargetCodec>(codec_idx);
            refresh_pending_paths();
            save_choices(choices);
        }

        if (selected_codec == TargetCodec::WLC1) {
            ImGui::SameLine(0.0f, 20.0f);
            ImGui::SetNextItemWidth(210.0f);
            const char* quality_labels[] = {
                "1 - Compact (Smallest)",
                "2 - Standard (Balanced)",
                "3 - High",
                "4 - Master (Largest)"
            };
            int q_idx = wlc_quality - 1;
            if (ImGui::Combo("WLC1 Quality", &q_idx, quality_labels, 4)) {
                wlc_quality = q_idx + 1;
                save_choices(choices);
            }
        }

        ImGui::Spacing();

        ImGui::AlignTextToFramePadding();
        ImGui::Text("Output Folder:");
        ImGui::SameLine();

        std::string folder_btn_label = output_dir_str.empty()
            ? "Same as source folder (Click to browse...)##outfolder"
            : (output_dir_str + "##outfolder");

        float clear_btn_w = output_dir_str.empty() ? 0.0f : 65.0f;
        float folder_btn_w = std::max(200.0f, ImGui::GetContentRegionAvail().x - clear_btn_w);

        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.18f, 0.20f, 0.25f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.25f, 0.29f, 0.36f, 1.0f));
        if (ImGui::Button(folder_btn_label.c_str(), ImVec2(folder_btn_w, 0))) {
            std::string chosen = open_native_folder_dialog("Select Output Folder");
            if (!chosen.empty()) {
                output_dir_str = chosen;
                refresh_pending_paths();
                save_choices(choices);
            }
        }
        ImGui::PopStyleColor(2);

        if (!output_dir_str.empty()) {
            ImGui::SameLine();
            if (ImGui::Button("Reset", ImVec2(55.0f, 0))) {
                output_dir_str.clear();
                refresh_pending_paths();
                save_choices(choices);
            }
        }

        ImGui::AlignTextToFramePadding();
        ImGui::Text("Watch Folder: ");
        ImGui::SameLine();
        const std::string watch_btn_label = (choices.watch.empty() ? "Off (Click to choose a folder...)" : choices.watch) + "##watchfolder";
        const float watch_btn_w = choices.watch.empty() ? 0.0f : 125.0f;
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.18f, 0.20f, 0.25f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.25f, 0.29f, 0.36f, 1.0f));
        if (ImGui::Button(watch_btn_label.c_str(), ImVec2(std::max(200.0f, ImGui::GetContentRegionAvail().x - watch_btn_w), 0))) {
            const std::string chosen = open_native_folder_dialog("Select Watch Folder");
            if (!chosen.empty()) {
                choices.watch = chosen;
                save_choices(choices);
            }
        }
        ImGui::PopStyleColor(2);
        ImGui::EndDisabled();

        if (!choices.watch.empty()) {
            const bool on = watcher.active();
            ImGui::SameLine();
            if (on) ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.10f, 0.48f, 0.30f, 1.0f));
            if (ImGui::Button(on ? "Stop Watching" : "Start Watching", ImVec2(115.0f, 0))) set_watching(!on);
            if (on) ImGui::PopStyleColor();
            if (watcher.active()) ImGui::TextColored(ImVec4(0.3f, 0.9f, 0.4f, 1.0f), "%s", watcher.status().c_str());
            else ImGui::TextDisabled("New files in the watch folder are converted with the choices above while watching is on.");
        }

        ImGui::Spacing();

        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.14f, 0.16f, 0.20f, 1.0f));
        ImGui::BeginChild("DropZone", ImVec2(-1, 68), true);
        ImGui::SetCursorPos(ImVec2(
            (ImGui::GetContentRegionAvail().x - ImGui::CalcTextSize("DRAG AND DROP VIDEO FILES OR FOLDERS HERE (.wlc, .mov, .mp4, .mkv, .mxf, .avi)").x) * 0.5f,
            (ImGui::GetContentRegionAvail().y - ImGui::CalcTextSize("DRAG AND DROP VIDEO FILES OR FOLDERS HERE (.wlc, .mov, .mp4, .mkv, .mxf, .avi)").y) * 0.5f
        ));
        ImGui::TextColored(ImVec4(0.75f, 0.85f, 0.95f, 1.0f),
            "DRAG AND DROP VIDEO FILES OR FOLDERS HERE (.wlc, .mov, .mp4, .mkv, .mxf, .avi)");
        ImGui::EndChild();
        ImGui::PopStyleColor();

        ImGui::Spacing();

        bool has_pending = false;
        {
            std::lock_guard<std::mutex> lock(jobs_mtx);
            for (const auto& j : jobs) {
                if (j.status == JobStatus::Pending) { has_pending = true; break; }
            }
        }

        if (!is_running) {
            ImGui::BeginDisabled(!has_pending);
            if (ImGui::Button("Start Batch Encode", ImVec2(180, 34))) {
                start_queue();
            }
            ImGui::EndDisabled();

            ImGui::SameLine();
            if (ImGui::Button("Clear Queue", ImVec2(120, 34))) {
                std::lock_guard<std::mutex> lock(jobs_mtx);
                jobs.clear();
            }
        } else {
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.75f, 0.20f, 0.20f, 1.0f));
            if (cancel_requested.load()) {
                ImGui::BeginDisabled();
                ImGui::Button("Cancelling...", ImVec2(180, 34));
                ImGui::EndDisabled();
            } else if (ImGui::Button("Cancel Encoding (Esc)", ImVec2(180, 34))) {
                cancel_all();
            }
            ImGui::PopStyleColor();
        }

        ImGui::SameLine(0.0f, 20.0f);
        ImGui::BeginGroup();
        ImGui::SetNextItemWidth(170.0f);
        const char* access_labels[] = {"Off", "This computer only", "The whole network"};
        int access_idx = static_cast<int>(remote.access());
        if (ImGui::Combo("Bitfocus Companion", &access_idx, access_labels, 3)) remote.set_access(static_cast<control::Access>(access_idx));
        ImGui::TextDisabled("%s", remote.access() == control::Access::Off ? "Companion cannot control the queue" : remote.status().c_str());
        ImGui::EndGroup();

        ImGui::Spacing();
        ImGui::Separator();
        ImGui::Spacing();

        ImGui::BeginChild("JobList", ImVec2(-1, -1), false);
        {
            std::lock_guard<std::mutex> lock(jobs_mtx);
            for (auto& job : jobs) {
                ImGui::PushID(&job);

                ImVec4 status_col = ImVec4(0.8f, 0.8f, 0.8f, 1.0f);
                if (job.status == JobStatus::Encoding) status_col = ImVec4(0.3f, 0.75f, 1.0f, 1.0f);
                else if (job.status == JobStatus::Done) status_col = ImVec4(0.3f, 0.9f, 0.4f, 1.0f);
                else if (job.status == JobStatus::Failed) status_col = ImVec4(1.0f, 0.35f, 0.35f, 1.0f);

                ImGui::TextColored(status_col, "%s  ->  %s", job.filename.c_str(), fs::path(job.output_path).filename().string().c_str());
                ImGui::ProgressBar(job.progress, ImVec2(-1, 18), job.info_text.c_str());
                ImGui::Spacing();

                ImGui::PopID();
            }
        }
        ImGui::EndChild();

        ImGui::End();

        ImGui::Render();
        int display_w, display_h;
        SDL_GL_GetDrawableSize(window, &display_w, &display_h);
        glViewport(0, 0, display_w, display_h);
        glClearColor(0.10f, 0.11f, 0.13f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
        SDL_GL_SwapWindow(window);
    }

    remote.stop();
    watcher.stop();
    cancel_requested = true;
    if (worker_thread.joinable()) worker_thread.join();

    if (logo.id != 0) glDeleteTextures(1, &logo.id);

    ImGui_ImplOpenGL3_Shutdown();
    ImGui_ImplSDL2_Shutdown();
    ImGui::DestroyContext();

    SDL_GL_DeleteContext(gl_context);
    SDL_DestroyWindow(window);
    SDL_Quit();
    crashlog::stop();
    return 0;
}
