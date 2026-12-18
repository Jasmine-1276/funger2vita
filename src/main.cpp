#include "termina/renderer.hpp"
#include "termina/audio.hpp"
#include "termina/video.hpp"
#include "termina/keyboard_input.hpp"
#include "termina/startup_log.hpp"
#include "termina/map_audit.hpp"
#include "termina/system_text_input.hpp"
#include "termina/asset_paths.hpp"
#include <SDL.h>
#include <chrono>
#include <iostream>
#include <numeric>
#if TERMINA_VITA
#include <psp2/kernel/threadmgr.h>
#endif

using namespace termina;

#if TERMINA_VITA && TERMINA_ENABLE_DEBUG_TOOLS
int runVitaDxt5Probe(const fs::path& path);
#include "termina/vita_dxt5.hpp"
#endif

#if TERMINA_VITA
// Keep the database and PNG decode staging within a bounded CPU heap.
extern "C" { unsigned int _newlib_heap_size_user = 192u * 1024u * 1024u; }
#endif

int main(int argc, char** argv) {
#if TERMINA_VITA
    fs::path startupLogPath = "ux0:/data/termina/termina.log";
#else
    fs::path startupLogPath = "termina.log";
#endif
    for (int i = 1; i + 1 < argc; ++i) {
        if (std::string(argv[i]) == "--log") startupLogPath = argv[i + 1];
    }
    std::string logError;
    if (!initializeStartupLog(startupLogPath, logError))
        std::cerr << logError << '\n';
    writeStartupLog("Process entered main.");
    try {
#if TERMINA_VITA && TERMINA_ENABLE_DEBUG_TOOLS
        for (int i = 1; i < argc; ++i) {
            if (std::string_view(argv[i]) == "--dxt5-probe") {
                if (i + 1 == argc) throw std::runtime_error("--dxt5-probe requires a DDS path");
                return runVitaDxt5Probe(argv[i + 1]);
            }
        }
#endif
#if TERMINA_VITA
        fs::path root = defaultVitaGameRoot("ux0:/data/termina");
        bool rootProvided = true;
#else
#if defined(TERMINA_DEFAULT_GAME_ROOT)
        fs::path root = TERMINA_DEFAULT_GAME_ROOT;
        bool rootProvided = true;
#else
        fs::path root = fs::current_path();
        bool rootProvided = false;
#endif
#endif
        fs::path assetRoot;
        fs::path saveDirectory;
        fs::path screenshotPath;
        fs::path movieCache;
#if TERMINA_VITA
        movieCache="ux0:/data/termina/movie-cache";
#endif
        bool fullscreen = false;
        bool startNewGame = false;
        bool ritualCorpseProbe = false;
        bool endingATest = false;
        bool videoTest = false;
        bool profileEffects = false;
        bool profileAuthoredFilters = false;
        bool profileSprint = false;
        bool profileSprintFilters = false;
        bool splitProfileAudio = false;
        bool bypassProfileFilters = false;
        int probeMap = 0, probeX = 0, probeY = 0;
        bool probeHidePlayer = false;
        std::vector<int> probeSwitches, probeLights;
        int demo = 0;
        fs::path auditPlanOutput;
        MapAuditOptions audit;
        for (int i = 1; i < argc; ++i) {
            const std::string arg = argv[i];
            if (arg == "--root" && i + 1 < argc) { root = argv[++i]; rootProvided = true; }
#if TERMINA_VITA && TERMINA_ENABLE_DEBUG_TOOLS
            else if (arg == "--dxt5-root" && i+1<argc) bc3::overrideRoot(std::string(argv[++i])+"/");
#endif
            else if (arg == "--build-map-audit-plan" && i + 1 < argc) auditPlanOutput = argv[++i];
            else if (arg == "--audit-map-transitions" && i + 1 < argc) audit.plan = argv[++i];
            else if (arg == "--audit-results" && i + 1 < argc) audit.results = argv[++i];
            else if (arg == "--audit-start" && i + 1 < argc) audit.start = std::stoi(argv[++i]);
            else if (arg == "--audit-count" && i + 1 < argc) audit.count = std::stoi(argv[++i]);
            else if (arg == "--audit-frames" && i + 1 < argc) audit.frames = std::stoi(argv[++i]);
            else if (arg == "--assets" && i + 1 < argc) { assetRoot = argv[++i]; }
            else if (arg == "--save-dir" && i + 1 < argc) { saveDirectory = argv[++i]; }
            else if (arg == "--log" && i + 1 < argc) { ++i; }
            else if (arg == "--log") throw std::runtime_error("--log requires a file path.");
            else if (arg == "--screenshot" && i + 1 < argc) { screenshotPath = argv[++i]; }
            else if (arg == "--fullscreen") fullscreen = true;
            else if (arg == "--new-game") startNewGame = true;
            else if (arg == "--scene-probe" && i + 3 < argc) {
                probeMap = std::stoi(argv[++i]);
                probeX = std::stoi(argv[++i]);
                probeY = std::stoi(argv[++i]);
            }
            else if (arg == "--probe-hide-player") probeHidePlayer = true;
            else if (arg == "--probe-switch" && i + 1 < argc) probeSwitches.push_back(std::stoi(argv[++i]));
            else if (arg == "--probe-light" && i + 1 < argc) probeLights.push_back(std::stoi(argv[++i]));
            else if (arg == "--ritual-corpse-probe") ritualCorpseProbe = true;
            else if (arg == "--demo-menu") demo = 1;
            else if (arg == "--demo-battle") demo = 2;
            else if (arg == "--demo-ending-a") endingATest = true;
            else if (arg == "--demo-video") videoTest = true;
            else if (arg == "--profile-effects") profileEffects = true;
            else if (arg == "--profile-authored-filters") profileAuthoredFilters = true;
            else if (arg == "--profile-sprint") profileSprint = true;
            else if (arg == "--profile-sprint-filters") {
                profileSprint = true;
                profileSprintFilters = true;
                splitProfileAudio = true;
            }
            else if (arg == "--profile-sprint-split-audio") {
                profileSprint = true;
                splitProfileAudio = true;
            }
            else if (arg == "--profile-authored-filters-off") {
                profileAuthoredFilters = true;
                bypassProfileFilters = true;
            }
            else if (arg == "--movie-cache" && i+1<argc) movieCache=argv[++i];
            else if (arg == "--start-map" || arg == "--start-x" || arg == "--start-y")
                throw std::runtime_error(arg + " was removed; start a game through the title screen.");
            else if (arg == "--help") {
#if TERMINA_VITA || defined(TERMINA_DEFAULT_GAME_ROOT)
                std::cout << "Usage: termina [--root GAME_DATA_FOLDER] [--assets DECRYPTED_ASSET_FOLDER] [--save-dir SAVE_FOLDER] [--log FILE] [--fullscreen] [--new-game] [--demo-menu|--demo-battle] [--screenshot OUTPUT.bmp]\n"
#else
                std::cout << "Usage: termina --root GAME_DATA_FOLDER [--assets DECRYPTED_ASSET_FOLDER] [--save-dir SAVE_FOLDER] [--log FILE] [--fullscreen] [--new-game] [--demo-menu|--demo-battle] [--screenshot OUTPUT.bmp]\n"
#endif
                             "GAME_DATA_FOLDER contains data/. --assets may contain img/ and audio/, an img/ folder, or a flat img/tilesets/ extraction. --save-dir overrides the separate native save directory.\n"
                             "The runtime references PNG/OGG files in place; no game assets are copied. --new-game skips the title and starts at System.json's configured position. --screenshot saves the first rendered frame as BMP and exits. --log selects the flushed startup/runtime log path.\n";
#if defined(TERMINA_DEFAULT_GAME_ROOT)
                std::cout << "This Windows build defaults to its configured game-data root; --root overrides it.\n";
#endif
                std::cout << "Diagnostics: --build-map-audit-plan OUTPUT.json generates a connection plan.\n"
                             "--scene-probe MAP X Y starts a fresh disposable map fixture with day 1 afternoon flags. It does not read a save.\n"
                             "--profile-effects measures five disposable GPU effects scenarios, then exits.\n"
                             "--profile-authored-filters measures active heartbeat filter windows at three authored call sites.\n"
                             "--profile-authored-filters-off replays the same events and camera motion but bypasses GPU filters for comparison.\n"
                             "--profile-sprint compares walking, sprinting, lighting bypass, and footstep bypass on three maps.\n"
                             "--ritual-corpse-probe spawns a corpse on the Map005 ritual circle, draws Gro-goroth, and starts a fresh disposable scene without reading a save.\n"
                             "--audit-map-transitions PLAN.json --audit-results OUTPUT.jsonl [--audit-start 0] [--audit-count 20] [--audit-frames 30] runs isolated load/render/audio cases without saves or map event execution.\n";
#if TERMINA_VITA
                std::cout << "On Vita, game data is discovered in ux0:/data/termina (converter output), with ux0:/data/termina/www as a legacy fallback. The default log is ux0:/data/termina/termina.log; --root and --log override them.\n";
#endif
                writeStartupLog("Command-line help requested.");
                return 0;
            }
        }
        writeStartupLog("Command line parsed; game root: " + root.string());
        if (!rootProvided) {
            writeStartupLog("Startup stopped: no game root was supplied.");
            std::cerr << "Specify the original game folder with --root. Example: termina --root /path/to/Termina/www\n";
            return 2;
        }
        writeStartupLog("Constructing Game and resolving game/assets paths.");
        Game game(root, assetRoot);
        if(!game.debugToolsEnabled() && (demo || videoTest || endingATest || ritualCorpseProbe || profileEffects || profileAuthoredFilters || profileSprint || probeMap>0 || !audit.plan.empty() || !auditPlanOutput.empty()))
            throw std::runtime_error("Debug/test launch options are unavailable in this build.");
        game.setSaveDirectory(saveDirectory);
        root = game.root();
        if(movieCache.empty())movieCache=root.parent_path()/"movie-cache";
#if TERMINA_VITA
        // Separate derived-media storage; never create/write anything in www.
        if(movieCache==fs::path("ux0:/data/termina/movie-cache")) {
            std::error_code movieDirectoryError;fs::create_directories(movieCache,movieDirectoryError);
        }
#endif
        if (!auditPlanOutput.empty()) {
            const Json plan = buildMapAuditPlan(root / "data");
            std::ofstream file(auditPlanOutput);
            file << plan.dump(2,' ',true) << '\n';
            if (!file) throw std::runtime_error("Cannot write audit plan.");
            std::cout << "Audit plan: " << plan.at("maps").size() << " maps, " << plan.at("cases").size()
                      << " cases, " << plan.at("unresolved").size() << " unresolved locations.\n";
            return 0;
        }
        writeStartupLog("Game paths resolved; initializing game data.");
        game.initialize();
        if (!audit.plan.empty()) {
            if (audit.results.empty()) throw std::runtime_error("--audit-results is required for a map audit.");
            return MapTransitionAudit::run(game,audit);
        }
        writeStartupLog("Game data initialized; title screen ready.");
        const std::array<int, 3> sprintMaps = profileSprintFilters
            ? std::array<int, 3>{111, 127, 134} : std::array<int, 3>{20, 87, 114};
        constexpr std::array<const char*, 4> sprintModes{"walk", "sprint", "sprint_no_lighting", "sprint_no_steps"};
        int sprintPhase = 0, sprintWarm = 60, sprintDirection = 1, sprintActiveFrames = 0;
        int sprintProfileFrames = 0;
        const int sprintModesPerMap = profileSprintFilters ? 1 : 4;
        std::array<int, 3> sprintLane{};
        std::vector<double> sprintTimes;
        double sprintUpdateMs = 0, sprintDrawMs = 0, sprintTilesMs = 0, sprintLightMs = 0, sprintDistance = 0;
        double sprintLastX = 0, sprintLastY = 0;
        const auto startSprintPhase = [&] {
            const int mode = profileSprintFilters ? 1 : sprintPhase % sprintModesPerMap;
            sprintLane = game.startSprintProfile(sprintMaps[sprintPhase / sprintModesPerMap],
                mode != 2, mode != 3, profileSprintFilters);
            sprintDirection = 1;
            sprintWarm = 60;
            sprintActiveFrames = 0;
            sprintProfileFrames = 0;
            sprintTimes.clear();
            sprintUpdateMs = sprintDrawMs = sprintTilesMs = sprintLightMs = sprintDistance = 0;
            sprintLastX = game.playerRenderX();
            sprintLastY = game.playerRenderY();
            writeStartupLog("Movement profile start map=" + std::to_string(game.mapId()) +
                " mode=" + sprintModes[mode] + " lane=" + std::to_string(sprintLane[0]) + ":" +
                std::to_string(sprintLane[1]) + " axis=" + (sprintLane[2] ? "vertical" : "horizontal"));
        };
        if (profileSprint) {
            startSprintPhase();
        } else if (profileAuthoredFilters) {
            game.startAuthoredFilterProfile(0);
        } else if (profileEffects) {
            game.setEffectsProfilePhase(0);
        } else if (videoTest) {
            game.startVideoTest();
        } else if (endingATest) {
            game.startEndingATest();
        } else if (ritualCorpseProbe) {
            game.startRitualCorpseSceneProbe();
        } else if (probeMap > 0) {
            game.startSceneProbe(probeMap, probeX, probeY, probeHidePlayer, probeSwitches, probeLights);
        } else if (demo) {
            game.startDemo(demo == 2);
        } else if (startNewGame) {
            writeStartupLog("Starting a new game at the configured start position.");
            (void)game.takeAudioCues();
            game.update(0.0, 0, 0, false, true, 0);
            std::cout << "[Termina] New game started at Map " << game.mapId()
                      << " (" << game.playerX() << ", " << game.playerY() << ").\n";
        } else if (game.startPreTitle()) {
            writeStartupLog("Running the HIME_PreTitleEvents pre-title map.");
        }
        int audioAffinityMask = 0;
#if TERMINA_VITA
        const auto mainThread = sceKernelGetThreadId();
        const int affinityResult = sceKernelChangeThreadCpuAffinityMask(mainThread, SCE_KERNEL_CPU_MASK_USER_0);
        writeStartupLog("Game thread affinity=" + std::to_string(sceKernelGetThreadCpuAffinityMask(mainThread)) +
            " result=" + std::to_string(affinityResult));
        if (affinityResult >= 0 && (!profileSprint || splitProfileAudio))
            audioAffinityMask = SCE_KERNEL_CPU_MASK_USER_1;
#else
        (void)splitProfileAudio;
#endif
        writeStartupLog("Initializing SDL renderer.");
        Renderer renderer;
        renderer.setSceneFiltersEnabled(!bypassProfileFilters);
        renderer.setMovementProfiling(profileSprint);
        if (!renderer.initialize(fullscreen)) {
            writeStartupLog("Renderer initialization failed.");
            return 2;
        }
        writeStartupLog("SDL renderer initialized.");
        VideoPlayer video; // Outlives the audio callback that consumes its ring.
        AudioManager audio;
        writeStartupLog("Initializing audio manager.");
        const bool audioReady = audio.initialize(profileSprint || audioAffinityMask != 0, audioAffinityMask);
        if (audioReady) {
            AudioCue heartbeat;
            heartbeat.action = "preload";
            heartbeat.category = "se";
            heartbeat.name = "heartbeat_387072__tobiasludwig__heartbeat_01";
            audio.process(heartbeat, game.assetRoot());

            AudioCue footstep;
            footstep.action = "preload";
            footstep.category = "se";
            std::error_code directoryError;
            const auto effects = game.assetRoot() / "audio" / "se";
            for (fs::directory_iterator it(effects, directoryError), end;
                 !directoryError && it != end; it.increment(directoryError)) {
                const auto& path = it->path();
                if (path.extension() != ".ogg") continue;
                const auto name = path.stem().string();
                if (name.rfind("footstep", 0) != 0) continue;
                std::error_code fileError;
                if (!it->is_regular_file(fileError)) continue;
                footstep.name = name;
                audio.process(footstep, game.assetRoot());
            }
        }
        video.setAudioAvailable(audioReady);
        std::uint64_t movieSerial=0;
        std::string preparedDayMovie;
        int preparedDayMap=-1;
        bool dayMovieAttempted=false;
        writeStartupLog(audioReady ? "Audio manager initialized." :
                        "Audio manager unavailable or initialization failed.");
        writeStartupLog("SDL text input deferred until an input prompt is active.");

        // Use SDL's game-controller abstraction when a mapped controller is available.
        // Keyboard controls remain available on desktop; this path is also the basis
        // for the Vita controls once the Vita SDL port supplies a controller mapping.
        SDL_GameController* controller = nullptr;
        auto openController = [&]() {
            if (controller) return;
            for (int i = 0; i < SDL_NumJoysticks(); ++i) {
                if (SDL_IsGameController(i)) {
                    controller = SDL_GameControllerOpen(i);
                    if (controller) break;
                }
            }
        };
        openController();
        writeStartupLog("Controller scan complete; entering the main loop.");
        startBackgroundLogging();
        KeyboardInput keyboard;
        ControllerInput controllerInput;

        bool running = true;
        bool textInputStarted = false;
#if TERMINA_VITA
        SystemTextInput systemTextInput;
        bool imeReleasePending = false;
#endif
        bool firstFrame = true;
        auto lastHeartbeat = std::chrono::steady_clock::now();
        int effectsPhase = 0, effectsWarmup = 180;
        bool authoredStackLastFrame = false;
        int authoredProfileFrames = 0;
        double lastUpdateMs = 0, lastDrawMs = 0, profileUpdateMs = 0, profileDrawMs = 0;
        std::vector<double> effectsFrameTimes;
        if (profileEffects || profileAuthoredFilters) effectsFrameTimes.reserve(300);
        Uint64 previous = SDL_GetPerformanceCounter();
        const Uint64 performanceFrequency = SDL_GetPerformanceFrequency();
        Uint64 nextFrameDeadline = previous;
        int pacingCap = game.framerateCap();
        while (running) {
            const Uint64 frameStart = SDL_GetPerformanceCounter();
            controllerInput.beginFrame();
            keyboard.beginFrame();
            bool systemInputOwned = false;
#if TERMINA_VITA
            systemInputOwned = systemTextInput.active() || imeReleasePending;
#endif
            bool action = false, accept = false, menuToggle = false;
            int choiceDelta = 0;
            SDL_Event event;
            while (SDL_PollEvent(&event)) {
                keyboard.processEvent(event);
                controllerInput.processEvent(event);
                if (event.type == SDL_QUIT) running = false;
                if (event.type == SDL_TEXTINPUT && !systemInputOwned)
                    game.appendInputText(event.text.text);
                if (event.type == SDL_CONTROLLERDEVICEADDED) openController();
                if (event.type == SDL_CONTROLLERDEVICEREMOVED && controller) {
                    SDL_Joystick* joystick = SDL_GameControllerGetJoystick(controller);
                    if (joystick && SDL_JoystickInstanceID(joystick) == event.cdevice.which) {
                        SDL_GameControllerClose(controller);
                        controller = nullptr;
                        controllerInput.reset();
                        openController();
                    }
                }
                if (systemInputOwned) continue;
                if (event.type == SDL_CONTROLLERBUTTONDOWN) {
                    if (event.cbutton.button == SDL_CONTROLLER_BUTTON_DPAD_UP) choiceDelta = -1;
                    if (event.cbutton.button == SDL_CONTROLLER_BUTTON_DPAD_DOWN) choiceDelta = 1;
                }
                if (event.type == SDL_KEYDOWN && !event.key.repeat) {
                    const SDL_Keycode key = event.key.keysym.sym;
                    if (key == SDLK_ESCAPE) {
                        if (game.titleScreenActive()) running = false;
                        else if (!game.battleState().active) menuToggle = true;
                    }
                    if (key == SDLK_HOME && game.demoActive() && game.battleState().active)
                        menuToggle = true;
                    if (key == SDLK_BACKSPACE) game.backspaceInputText();
                    if (key == SDLK_RETURN || key == SDLK_SPACE || key == SDLK_z) { action = true; accept = true; }
                    if (key == SDLK_UP || key == SDLK_w) choiceDelta = -1;
                    if (key == SDLK_DOWN || key == SDLK_s) choiceDelta = 1;
                    if (key == SDLK_F5) game.toggleDebugMenu();
                    if (key == SDLK_F9 && !game.debugMenu().open) game.openLoadScene();
                    if (key == SDLK_PAGEUP && game.fileSceneActive()) game.moveFilePage(-1);
                    if (key == SDLK_PAGEDOWN && game.fileSceneActive()) game.moveFilePage(1);
                }
            }
            if (!systemInputOwned && controllerInput.confirmPressedThisFrame()) {
                action = true;
                accept = true;
            }
            if (!systemInputOwned && (controllerInput.pausePressedThisFrame() ||
                (controllerInput.cancelPressedThisFrame() &&
                 game.menuPage() != MenuPage::Closed))) {
                menuToggle = true;
            }
            if (!systemInputOwned && controllerInput.debugMenuPressedThisFrame()) {
                if(game.fileSceneActive())game.moveFilePage(1);
                else game.toggleDebugMenu();
            }
            if (!systemInputOwned && game.fileSceneActive() && controllerInput.filePageUpPressedThisFrame()) game.moveFilePage(-1);
            bool shiftPressed = keyboard.shiftDown() ||
                controllerInput.sprintDown() ||
                (controller && SDL_GameControllerGetAttached(controller) &&
                 SDL_GameControllerGetAxis(controller, SDL_CONTROLLER_AXIS_TRIGGERLEFT) > 16000);
            int mx = keyboard.moveX();
            int my = keyboard.moveY();
            if (controller && SDL_GameControllerGetAttached(controller)) {
                const Sint16 ax = SDL_GameControllerGetAxis(controller, SDL_CONTROLLER_AXIS_LEFTX);
                const Sint16 ay = SDL_GameControllerGetAxis(controller, SDL_CONTROLLER_AXIS_LEFTY);
                if (mx == 0) {
                    if (controllerInput.moveX() < 0 || ax < -12000) mx = -1;
                    else if (controllerInput.moveX() > 0 || ax > 12000) mx = 1;
                }
                if (my == 0) {
                    if (controllerInput.moveY() < 0 || ay < -12000) my = -1;
                    else if (controllerInput.moveY() > 0 || ay > 12000) my = 1;
                }
            }
            if (!game.diagonalMovementEnabled() || game.menuPage() != MenuPage::Closed) {
                keyboard.applyPreferredAxis(mx, my);
            }
            bool cancelPressed = keyboard.down(SDL_SCANCODE_ESCAPE) ||
                controllerInput.cancelDown();
            if(game.battleState().active)cancelPressed=keyboard.pressedThisFrame(SDL_SCANCODE_ESCAPE) ||
                controllerInput.cancelPressedThisFrame();
#if TERMINA_VITA
            if (systemInputOwned) {
                mx = my = choiceDelta = 0;
                action = accept = menuToggle = cancelPressed = shiftPressed = false;
                if (systemTextInput.active()) {
                    std::string editedText;
                    const auto result = !renderer.loadingAssets() && !audio.loadingAssets()
                        ? systemTextInput.poll(editedText) : SystemTextInput::Result::Pending;
                    if (result != SystemTextInput::Result::Pending) {
                        if (result == SystemTextInput::Result::Accepted) {
                            game.replaceInputText(editedText);
                            accept = true;
                        } else cancelPressed = true;
                        imeReleasePending = true;
                    }
                } else if (!controllerInput.down(SDL_CONTROLLER_BUTTON_A) &&
                           !controllerInput.cancelDown() &&
                           !keyboard.down(SDL_SCANCODE_RETURN) &&
                           !keyboard.down(SDL_SCANCODE_ESCAPE)) {
                    // The button dismissing the IME must not choose a difficulty
                    // or cancel the character selection on the next frame.
                    imeReleasePending = false;
                }
            }
#endif
            const Uint64 now = SDL_GetPerformanceCounter();
            if (!systemInputOwned && (controllerInput.pressedThisFrame(SDL_CONTROLLER_BUTTON_Y) ||
                keyboard.pressedThisFrame(SDL_SCANCODE_E))) game.activateEnGarde();
            const double dt = static_cast<double>(now - previous) / static_cast<double>(SDL_GetPerformanceFrequency());
            previous = now;
            if (profileSprint) {
                const auto& filters = objectValue(game.pluginState(), "filters");
                const bool fullStack = filters.contains("SATURATION") && filters.contains("OLDTIME") &&
                    filters.contains("MOTION") && filters.contains("SATURATION2") &&
                    filters.contains("MOTION2") && filters.contains("RGB2");
                if (sprintWarm == 0 &&
                    (!profileSprintFilters || (fullStack && game.playerSprinting()))) {
                    sprintTimes.push_back(dt * 1000.0);
                    sprintActiveFrames += game.playerSprinting();
                    sprintDistance += std::abs(game.playerRenderX() - sprintLastX) +
                        std::abs(game.playerRenderY() - sprintLastY);
                    sprintUpdateMs += lastUpdateMs;
                    sprintDrawMs += lastDrawMs;
                    const auto ticks = renderer.movementProfileTicks();
                    sprintTilesMs += ticks[0] * 1000.0 / performanceFrequency;
                    sprintLightMs += ticks[1] * 1000.0 / performanceFrequency;
                } else if (sprintWarm > 0 && !renderer.loadingAssets() && !audio.loadingAssets()) {
                    --sprintWarm;
                }
                if (profileSprintFilters && sprintWarm == 0) {
                    game.repeatAuthoredFilterPulse(true);
                    if (++sprintProfileFrames > 1200)
                        throw std::runtime_error("Not enough simultaneous sprint and filter frames");
                }
                if (sprintTimes.size() == 180) {
                    const double total = std::accumulate(sprintTimes.begin(), sprintTimes.end(), 0.0);
                    std::sort(sprintTimes.begin(), sprintTimes.end());
                    const auto late = std::count_if(sprintTimes.begin(), sprintTimes.end(), [](double ms) { return ms > 25; });
                    writeStartupLog("Movement profile map=" + std::to_string(game.mapId()) +
                        " mode=" + (profileSprintFilters ? "sprint_authored_filters" : sprintModes[sprintPhase % sprintModesPerMap]) +
                        " fps=" + std::to_string(180000.0 / total) +
                        " p99_ms=" + std::to_string(sprintTimes[178]) +
                        " max_ms=" + std::to_string(sprintTimes.back()) +
                        " late=" + std::to_string(late) +
                        " avg_update_ms=" + std::to_string(sprintUpdateMs / 180) +
                        " avg_draw_present_ms=" + std::to_string(sprintDrawMs / 180) +
                        " avg_tiles_cpu_ms=" + std::to_string(sprintTilesMs / 180) +
                        " avg_lighting_cpu_ms=" + std::to_string(sprintLightMs / 180) +
                        " movement_tiles=" + std::to_string(sprintDistance) +
                        " sprint_frames=" + std::to_string(sprintActiveFrames));
                    if (++sprintPhase == static_cast<int>(sprintMaps.size()) * sprintModesPerMap) break;
                    startSprintPhase();
                }
                sprintLastX = game.playerRenderX();
                sprintLastY = game.playerRenderY();
                const int position = sprintLane[2] ? game.playerY() : game.playerX();
                if (position <= sprintLane[0]) sprintDirection = 1;
                if (position >= sprintLane[1]) sprintDirection = -1;
                mx = sprintWarm ? 0 : sprintLane[2] ? 0 : sprintDirection;
                my = sprintWarm ? 0 : sprintLane[2] ? sprintDirection : 0;
                shiftPressed = profileSprintFilters || sprintPhase % sprintModesPerMap != 0;
                action = accept = menuToggle = cancelPressed = false;
            }
            const Uint64 updateStart = profileAuthoredFilters || profileSprint ? SDL_GetPerformanceCounter() : 0;
            if (firstFrame) writeStartupLog("First main-loop update beginning.");
            {
                if (game.videoActive() || (!renderer.loadingAssets() && !audio.loadingAssets())) {
                    if(game.menuPage()==MenuPage::Save && (action || accept))game.captureSaveAudioState(audio.saveState());
                    // Storage/driver stalls must not fast-forward authored
                    // events past sounds that have yet to reach the worker.
                    game.update(std::min(dt, 0.1), mx, my, action, accept, choiceDelta,
                                shiftPressed, menuToggle, cancelPressed, true);
                }
            }
            if (game.takeDebugSaveRequest()) game.saveDebugGame();
            const Dialogue& dialogue = game.dialogue();
            const bool textInputRequired =
                dialogue.visible && dialogue.inputMode;
            if (textInputRequired != textInputStarted) {
#if TERMINA_VITA
                if (textInputRequired && !dialogue.numericInput) {
                    if (!systemTextInput.begin(dialogue.inputText, dialogue.inputMaxLength)) {
                        game.addDiagnostic("Could not open the Vita name keyboard: " +
                            std::to_string(systemTextInput.error()));
                    }
                } else if (textInputRequired) SDL_StartTextInput();
                else {
                    systemTextInput.close();
                    SDL_StopTextInput();
                }
#else
                if (textInputRequired) {
                    SDL_StartTextInput();
                    writeStartupLog("SDL text input started for an active dialogue input prompt.");
                } else {
                    SDL_StopTextInput();
                    writeStartupLog("SDL text input stopped; no dialogue input prompt is active.");
                }
#endif
                textInputStarted = textInputRequired;
            }
            audio.setOptionVolumes(game.optionVolumes());
            audio.setScreenVisibility(renderer.audioVisibility(game));
            if (profileSprint)
                lastUpdateMs = (SDL_GetPerformanceCounter() - updateStart) * 1000.0 / performanceFrequency;
            if (profileAuthoredFilters) {
                const double updateMs = (SDL_GetPerformanceCounter() - updateStart) * 1000.0 / performanceFrequency;
                // dt belongs to the previously presented frame, not the state
                // just produced by this update. Count only full filter windows.
                const auto& filters = objectValue(game.pluginState(), "filters");
                const bool fullStack = filters.contains("SATURATION") && filters.contains("OLDTIME") &&
                    filters.contains("MOTION") && filters.contains("SATURATION2") &&
                    filters.contains("MOTION2") && filters.contains("RGB2");
                if (!renderer.loadingAssets()) {
                    ++authoredProfileFrames;
                    if (effectsWarmup > 0) --effectsWarmup;
                    else if (authoredStackLastFrame) {
                        effectsFrameTimes.push_back(dt * 1000);
                        profileUpdateMs += lastUpdateMs;
                        profileDrawMs += lastDrawMs;
                    }
                    if (effectsWarmup <= 0) game.repeatAuthoredFilterPulse();
                }
                authoredStackLastFrame = fullStack && !renderer.loadingAssets();
                lastUpdateMs = updateMs;
                if (authoredProfileFrames > 2400 && effectsFrameTimes.size() < 300)
                    throw std::runtime_error("Authored filter profile did not observe enough active frames.");
            }
            if (profileEffects || profileAuthoredFilters) {
                if (!profileAuthoredFilters) {
                    if (effectsWarmup > 0) --effectsWarmup;
                    else effectsFrameTimes.push_back(dt * 1000);
                }
                if (effectsFrameTimes.size() == 300) {
                    const double total = std::accumulate(effectsFrameTimes.begin(), effectsFrameTimes.end(), 0.0);
                    std::sort(effectsFrameTimes.begin(), effectsFrameTimes.end());
                    const auto missed = std::count_if(effectsFrameTimes.begin(), effectsFrameTimes.end(),
                        [](double ms) { return ms > 25; });
                    writeStartupLog(std::string(profileAuthoredFilters ? "Authored filter profile" : "Effects profile") +
                        " phase=" + std::to_string(effectsPhase) + " map=" + std::to_string(game.mapId()) +
                        " fps=" + std::to_string(300000.0 / total) +
                        " p99_ms=" + std::to_string(effectsFrameTimes[296]) +
                        " max_ms=" + std::to_string(effectsFrameTimes.back()) +
                        " frames_over_25ms=" + std::to_string(missed) +
                        (profileAuthoredFilters
                            ? std::string(" filters=") + (bypassProfileFilters ? "off" : "on") +
                                " avg_update_ms=" + std::to_string(profileUpdateMs / 300.0) +
                                " avg_draw_present_ms=" + std::to_string(profileDrawMs / 300.0)
                            : ""));
                    if (++effectsPhase == (profileAuthoredFilters ? 3 : 5)) break;
                    if (profileAuthoredFilters) game.startAuthoredFilterProfile(effectsPhase);
                    else game.setEffectsProfilePhase(effectsPhase);
                    effectsFrameTimes.clear();
                    effectsWarmup = 120;
                    authoredProfileFrames = 0;
                    profileUpdateMs = profileDrawMs = 0;
                    authoredStackLastFrame = false;
                }
            }
            for (const auto& cue : game.takeAudioCues()) audio.process(cue, game.assetRoot());
            {
                audio.update(std::min(dt, 0.1));
            }
            if (firstFrame) writeStartupLog("First renderer draw beginning.");
            if(!game.dayTitleActive() && !game.videoActive())dayMovieAttempted=false;
            if(!game.videoActive() && !movieSerial && game.mapId()==129 && game.dayTitleActive() && !dayMovieAttempted && preparedDayMovie.empty()) {
                for(const auto& picture:game.screenPictures().items()) {
                    const auto name=jString(picture.value(),"name");
                    if(name.size()!=5 || name.rfind("day_",0)!=0 || name[4]<'1' || name[4]>'3')continue;
                    preparedDayMovie=name[4]=='1'?"monologue1":name[4]=='2'?"sulfur":"gods";
                    bool usesMovie=false;
                    for(const auto& event:game.map().runtimeEvents)if(const auto* page=game.selectedPage(event))
                        for(const auto& command:arrayValue(*page,"list"))
                            if(jInt(command,"code")==261 && stringAt(arrayValue(command,"parameters"),0)==preparedDayMovie)
                                usesMovie=true;
                    // Picture-only variants need their budget for image frames,
                    // not a decoder for a film that this page never plays.
                    if(!usesMovie){preparedDayMovie.clear();dayMovieAttempted=true;break;}
                    preparedDayMap=game.mapId();
                    dayMovieAttempted=true;
                    const auto path=VideoPlayer::resolveMovie(game.assetRoot(),movieCache,preparedDayMovie);
                    writeStartupLog("Preparing day-card movie "+preparedDayMovie+" during static card");
                    video.start(path,true);
                    break;
                }
            }
            if(!game.videoActive() && !preparedDayMovie.empty() &&
                (!game.dayTitleActive() || game.mapId()!=preparedDayMap)) {
                video.stop();preparedDayMovie.clear();preparedDayMap=-1;
            }
            if(game.videoActive() && movieSerial!=game.videoSerial()) {
                audio.setMovieAudio(nullptr);
                movieSerial=game.videoSerial();
                const auto path=VideoPlayer::resolveMovie(game.assetRoot(),movieCache,game.videoName());
                writeStartupLog("Starting movie "+game.videoName()+" from "+path.string());
                if(preparedDayMovie==game.videoName())video.play();
                else video.start(path);
                preparedDayMovie.clear();preparedDayMap=-1;
                audio.setMovieAudio(&video.audio());
            }
            if(!game.videoActive() && movieSerial) {
                audio.setMovieAudio(nullptr);video.stop();movieSerial=0;
            }
            renderer.setVideoPlayer(game.videoActive() || !preparedDayMovie.empty()?&video:nullptr);
            const Uint64 drawStart = profileAuthoredFilters || profileSprint ? SDL_GetPerformanceCounter() : 0;
            if (!renderer.draw(game, screenshotPath, dt)) {
                writeStartupLog("Renderer::draw returned failure.");
                return 2;
            }
            if (profileAuthoredFilters || profileSprint)
                lastDrawMs = (SDL_GetPerformanceCounter() - drawStart) * 1000.0 / performanceFrequency;
            if(movieSerial && video.finished()) {
                const auto stats=video.statistics();
                writeStartupLog("Movie finished: decoded="+std::to_string(stats.decoded)+", submitted="+
                    std::to_string(stats.presented)+", dropped="+std::to_string(stats.dropped)+", seconds="+
                    std::to_string(stats.seconds)+", size="+std::to_string(stats.width)+"x"+std::to_string(stats.height)+
                    ", gpu_yuv="+std::to_string(stats.gpuColorConversion)+", error="+video.error());
                game.finishVideo(movieSerial,video.error());
                audio.setMovieAudio(nullptr);video.stop();movieSerial=0;renderer.setVideoPlayer(nullptr);
            }
            audio.setScreenVisibility(renderer.audioVisibility(game));
            for(const auto& cue:renderer.takeBattleAudioPreloads()) audio.process(cue,game.assetRoot());
            if (firstFrame) {
                writeStartupLog("First main-loop frame completed.");
                firstFrame = false;
                lastHeartbeat = std::chrono::steady_clock::now();
            } else if (std::chrono::steady_clock::now() - lastHeartbeat >=
                       std::chrono::seconds(10)) {
                const std::string scene = game.titleScreenActive() ? "title" :
                    game.battleState().active ? "battle" : "map";
                writeStartupLog("Runtime heartbeat; scene=" + scene +
                    ", map=" + std::to_string(game.mapId()));
                lastHeartbeat = std::chrono::steady_clock::now();
            }
            if (!screenshotPath.empty()) running = false;
            const int cap = game.framerateCap();
            if (cap != pacingCap) {
                pacingCap = cap;
                nextFrameDeadline = frameStart;
            }
            if (running && performanceFrequency > 0 &&
                (cap == 30 || !renderer.presentationVSync())) {
                const Uint64 frameBudgetTicks = performanceFrequency / cap;
                nextFrameDeadline += frameBudgetTicks;
                Uint64 clock = SDL_GetPerformanceCounter();
                // Do not accumulate catch-up frames after loading or a stall.
                if (clock > nextFrameDeadline) nextFrameDeadline = clock;
                while (clock < nextFrameDeadline) {
                    const Uint64 delayMilliseconds =
                        (nextFrameDeadline - clock) * 1000 / performanceFrequency;
                    SDL_Delay(static_cast<Uint32>(std::max<Uint64>(1, delayMilliseconds)));
                    clock = SDL_GetPerformanceCounter();
                }
            } else {
                nextFrameDeadline = SDL_GetPerformanceCounter();
            }
        }
        if (controller) SDL_GameControllerClose(controller);
        if (textInputStarted) SDL_StopTextInput();
        writeStartupLog("Main loop exited normally.");
        return 0;
    } catch (const std::exception& e) {
        writeStartupLog(std::string("Fatal exception: ") + e.what());
        std::cerr << "Fatal: " << e.what() << '\n';
        return 1;
    }
}
