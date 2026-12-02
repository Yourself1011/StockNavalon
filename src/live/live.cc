// The live game (docs/live.md): loaded into the running app with
// DYLD_INSERT_LIBRARIES, it hands the app's AI seats to stockNavalon. The
// app's bot plays a seat command by command, asking AI.GetMove for each
// (after CommandTriggerUtils.TryGetTriggerCommand for a pending reward or
// offer); both are hooked, and each call is a decision sent to whoever is
// connected to the socket (python -m stocknavalon.live). It can ask about the
// game in the oracle's terms (version, initial, commands, state, legal) before it
// answers: play the k-th legal command, or pass (the app's own AI decides).
// With nobody connected, or on any error, the app's AI plays as always.
// Between decisions, the app's game is watched once a frame (GameManager.Update)
// and sent as an event, answered by nothing, when it's new to the connection or
// has new commands: so it's followed from the moment the app opens a game, or
// mid-game from the moment stockNavalon connects.
//
// Everything about the game runs on the app's main thread, inside the hooked
// call; only the socket's accept loop has a thread of its own.

#include "dump.h"
#include "game.h"
#include "hex.h"
#include "hook.h"
#include "il2cpp.h"

#include <atomic>
#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <mach-o/nlist.h>
#include <poll.h>
#include <sstream>
#include <string>
#include <sys/socket.h>
#include <sys/un.h>
#include <mutex>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

using namespace il2cpp;

// ---- logging ----

void say(const char *format, ...) {
    static FILE *log = [] {
        const char *path = std::getenv("STOCKNAVALON_LIVE_LOG");
        return std::fopen(path ? path : "/tmp/stocknavalon-live.log", "a");
    }();
    va_list args;
    va_start(args, format);
    if (log != nullptr) {
        std::vfprintf(log, format, args);
        std::fputc('\n', log);
        std::fflush(log);
    }
    va_end(args);
}

// ---- the socket ----

std::atomic<int> client{-1};
// a new connection, not yet sent the game (watch)
std::atomic<bool> fresh{false};

std::string socketPath() {
    const char *path = std::getenv("STOCKNAVALON_LIVE_SOCKET");
    return path ? path : "/tmp/stocknavalon-live.sock";
}

void acceptLoop() {
    std::string path = socketPath();
    int server = socket(AF_UNIX, SOCK_STREAM, 0);
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    std::strncpy(address.sun_path, path.c_str(), sizeof address.sun_path - 1);
    unlink(path.c_str());
    if (server < 0 || bind(server, reinterpret_cast<sockaddr *>(&address), sizeof address) != 0 ||
        listen(server, 1) != 0) {
        say("can't listen on %s: %s", path.c_str(), std::strerror(errno));
        return;
    }
    say("listening on %s", path.c_str());
    while (true) {
        int fd = accept(server, nullptr, nullptr);
        if (fd < 0) {
            continue;
        }
        // the newest connection wins
        fresh = true;
        int old = client.exchange(fd);
        if (old >= 0) {
            close(old);
        }
        say("stockNavalon connected");
    }
}

// what's been read from the socket and not yet taken as lines
std::string pending;

// the line read, or false: the connection's gone (or silent too long)
bool readLine(int fd, std::string &line) {
    line.clear();
    while (true) {
        std::size_t end = pending.find('\n');
        if (end != std::string::npos) {
            line = pending.substr(0, end);
            pending.erase(0, end + 1);
            return true;
        }
        pollfd p{fd, POLLIN, 0};
        // a search takes seconds; minutes means something's wrong
        if (poll(&p, 1, 300'000) <= 0) {
            return false;
        }
        char buffer[65536];
        ssize_t n = read(fd, buffer, sizeof buffer);
        if (n <= 0) {
            pending.clear();
            return false;
        }
        pending.append(buffer, static_cast<std::size_t>(n));
    }
}

bool writeLine(int fd, const std::string &text) {
    // (events and decisions are both the main thread's, but in case)
    static std::mutex writing;
    std::lock_guard<std::mutex> lock(writing);
    std::string line = text + "\n";
    std::size_t done = 0;
    while (done < line.size()) {
        ssize_t n = write(fd, line.data() + done, line.size() - done);
        if (n <= 0) {
            return false;
        }
        done += static_cast<std::size_t>(n);
    }
    return true;
}

void drop(int fd) {
    if (client.compare_exchange_strong(fd, -1)) {
        close(fd);
        say("stockNavalon disconnected: the app's AI plays");
    }
}

// ---- the game ----

Object *member(Object *o, const char *name) {
    Field *f = class_get_field_from_name(object_get_class(o), name);
    if (f == nullptr) {
        throw std::runtime_error(std::string("no field ") + name);
    }
    return *reinterpret_cast<Object **>(reinterpret_cast<char *>(o) + field_get_offset(f));
}

uint8_t playerId(Object *player) {
    Field *f = class_get_field_from_name(object_get_class(player), "<Id>k__BackingField");
    return *reinterpret_cast<uint8_t *>(reinterpret_cast<char *>(player) + field_get_offset(f));
}

Object *callStatic(const char *assembly, const char *klass, const char *method) {
    return invoke(findMethod(findClass(image(assembly), "", klass), method, 0), nullptr, nullptr);
}

// The local person's id (GameManager.LocalPlayer), or -1
int localPlayer() {
    try {
        Object *player = callStatic("PolytopiaAssembly.dll", "GameManager", "get_LocalPlayer");
        return player ? playerId(player) : -1;
    } catch (const std::exception &) {
        return -1;
    }
}

// What a decision ends in
struct Answer {
    enum { PASS, PLAY, NONE } kind = PASS;
    Object *command = nullptr;
};

// The app's own game (GameManager.GameState), or null: in the oracle, which
// stands in for the app in check.py, there's none
Object *appGame() {
    try {
        return callStatic("PolytopiaAssembly.dll", "GameManager", "get_GameState");
    } catch (const std::exception &) {
        return nullptr;
    }
}

// the app's game's starting state (ClientBase.initialGameState), or null
Object *initialState() {
    try {
        Object *session = callStatic("PolytopiaAssembly.dll", "GameManager", "get_Client");
        return session ? member(session, "initialGameState") : nullptr;
    } catch (const std::exception &) {
        return nullptr;
    }
}

void release(std::vector<GCHandle> &legal) {
    for (GCHandle h : legal) {
        gchandle_free(h);
    }
    legal.clear();
}

// The answer to a request about `state` (docs/live.md); `legal` keeps the
// last legal list for a decision's play. Throws on a bad request.
std::string serve(const std::string &request, std::istringstream &words, Object *state,
                  std::vector<GCHandle> &legal) {
    if (request == "version") {
        return "{\"version\":" +
               std::to_string(*static_cast<int *>(object_unbox(
                   callStatic("GameLogicAssembly.dll", "VersionManager", "get_GameVersion")))) +
               "}";
    }
    if (request == "initial") {
        Object *initial = initialState();
        if (initial == nullptr) {
            throw std::runtime_error("no initial state");
        }
        return oracle::savedState(initial);
    }
    if (state == nullptr) {
        throw std::runtime_error("no game");
    }
    if (request == "commands") {
        int from = 0;
        words >> from;
        return oracle::commandsSince(state, from);
    }
    if (request == "state") {
        return oracle::dump(state);
    }
    if (request == "legal") {
        release(legal);
        std::string reply = "[";
        for (Object *command : oracle::legalCommands(state)) {
            reply += (legal.empty() ? "" : ",") + oracle::dump(command);
            legal.push_back(gchandle_new(command, false));
        }
        return reply + "]";
    }
    throw std::runtime_error("unknown request " + request);
}

std::string errorReply(const std::exception &e) {
    std::string text = e.what();
    for (char &c : text) {
        if (c == '"' || c == '\\' || c == '\n') {
            c = ' ';
        }
    }
    return "{\"error\":\"" + text + "\"}";
}

// One decision: told to the connected side, then its requests answered
// until it decides. Any failure is a pass.
Answer decide(const char *kind, Object *state, int player) {
    int fd = client.load();
    if (fd < 0) {
        return {};
    }
    std::vector<GCHandle> legal;
    try {
        std::string hello = std::string("{\"decide\":\"") + kind + "\",\"player\":" + std::to_string(player) +
                            ",\"local\":" + std::to_string(localPlayer()) + "}";
        if (!writeLine(fd, hello)) {
            drop(fd);
            return {};
        }
        std::string line;
        while (readLine(fd, line)) {
            std::istringstream words(line);
            std::string request;
            words >> request;
            if (request == "pass") {
                release(legal);
                return {};
            }
            if (request == "none") {
                release(legal);
                return {Answer::NONE, nullptr};
            }
            std::string reply;
            // no collection during a request: what it builds is held in our
            // own memory, which the collector doesn't scan (as in the oracle)
            gc_disable();
            try {
                if (request == "play") {
                    std::size_t k = 0;
                    words >> k;
                    if (k >= legal.size()) {
                        throw std::runtime_error("no legal command " + std::to_string(k));
                    }
                    Answer answer{Answer::PLAY, gchandle_get_target(legal[k])};
                    gc_enable();
                    release(legal);
                    return answer;
                }
                reply = serve(request, words, state, legal);
            } catch (const std::exception &e) {
                reply = errorReply(e);
            }
            gc_enable();
            if (!writeLine(fd, reply)) {
                break;
            }
        }
    } catch (const std::exception &e) {
        say("decision failed: %s", e.what());
    }
    release(legal);
    drop(fd);
    return {};
}

// ---- the hooks ----

using InitFn = int (*)(const char *);
using InitUtf16Fn = int (*)(const char16_t *);
using GetMoveFn = Object *(*)(Object *, Object *, int, const Method *);
using TriggerFn = bool (*)(Object *, Object **, const Method *);
InitFn originalInit = nullptr;
InitUtf16Fn originalInitUtf16 = nullptr;
GetMoveFn originalGetMove = nullptr;
TriggerFn originalTrigger = nullptr;
// a decision in progress (the AI doesn't call itself, but if it did, the
// inner call would be the app's)
bool deciding = false;

Object *getMove(Object *state, Object *player, int specific, const Method *method) {
    // a request for a particular kind of command is the app's own business
    if (deciding || specific != 0 || player == nullptr || client.load() < 0) {
        return originalGetMove(state, player, specific, method);
    }
    deciding = true;
    Answer a = decide("move", state, playerId(player));
    deciding = false;
    return a.kind == Answer::PLAY ? a.command : originalGetMove(state, player, specific, method);
}

bool trigger(Object *state, Object **command, const Method *method) {
    if (deciding || client.load() < 0) {
        return originalTrigger(state, command, method);
    }
    int player = -1;
    try {
        player = *static_cast<uint8_t *>(object_unbox(
            invoke(findMethod(object_get_class(state), "get_CurrentPlayer", 0), state, nullptr)));
    } catch (const std::exception &e) {
        say("no current player: %s", e.what());
        return originalTrigger(state, command, method);
    }
    deciding = true;
    Answer a = decide("trigger", state, player);
    deciding = false;
    if (a.kind == Answer::NONE) {
        // no trigger: the AI's GetMove is asked next, and the pending
        // answer is among the legal commands there
        *command = nullptr;
        return false;
    }
    if (a.kind == Answer::PLAY) {
        *command = a.command;
        return true;
    }
    return originalTrigger(state, command, method);
}

using UpdateFn = void (*)(Object *, const Method *);
UpdateFn originalUpdate = nullptr;

// the game as last sent: its starting state (held, so no later game's can
// take its address) and how many of its commands
GCHandle sentInitial = nullptr;
int sentCount = 0;

// The app's game, sent if it's new to the connection or has new commands:
// {"event": "game", "local", "from", "since" (as commands <from> answers),
// "initial" (for a new one)}
void watch() {
    int fd = client.load();
    if (fd < 0) {
        return;
    }
    bool newConnection = fresh.exchange(false);
    gc_disable();
    try {
        Object *state = appGame();
        Object *initial = state ? initialState() : nullptr;
        if (initial != nullptr) {
            bool newGame = newConnection || sentInitial == nullptr || gchandle_get_target(sentInitial) != initial;
            int count = oracle::commandCount(state);
            if (newGame || count != sentCount) {
                // (fewer commands than sent: the game was taken back, so sent again)
                int from = newGame || count < sentCount ? 0 : sentCount;
                std::string event = "{\"event\":\"game\",\"local\":" + std::to_string(localPlayer()) +
                                    ",\"from\":" + std::to_string(from) +
                                    ",\"since\":" + oracle::commandsSince(state, from);
                if (from == 0) {
                    event += ",\"initial\":" + oracle::savedState(initial);
                }
                if (!writeLine(fd, event + "}")) {
                    drop(fd);
                } else {
                    if (sentInitial != nullptr) {
                        gchandle_free(sentInitial);
                    }
                    sentInitial = gchandle_new(initial, false);
                    sentCount = count;
                }
            }
        } else if (newConnection) {
            fresh = true;  // no game open yet: sent once there is
        }
    } catch (const std::exception &e) {
        say("game not sent: %s", e.what());
    }
    gc_enable();
}

void update(Object *manager, const Method *method) {
    originalUpdate(manager, method);
    if (!deciding) {
        watch();
    }
}

void *methodPointer(const char *assembly, const char *klass, const char *method, int params) {
    const Method *m = findMethod(findClass(image(assembly), "", klass), method, params);
    // a MethodInfo starts with its compiled code's address
    return *reinterpret_cast<void *const *>(m);
}

// the game's library, once loaded
const mach_header *gameLibrary = nullptr;

// Once the app has started the runtime: the AI's calls hooked, and the socket
bool started = false;
void afterInit() {
    if (started) {
        return;
    }
    started = true;
    try {
        Dl_info info{};
        dladdr(gameLibrary, &info);
        void *handle = dlopen(info.dli_fname, RTLD_NOLOAD | RTLD_NOW);
        if (handle == nullptr) {
            throw std::runtime_error(std::string("can't reach the game's library: ") + dlerror());
        }
        il2cpp::bind(handle);
        oracle::attachRunning();
        struct Target {
            const char *klass, *method;
            int params;
            void *replacement;
            void **original;
        };
        for (Target t : {Target{"AI", "GetMove", 3, reinterpret_cast<void *>(&getMove),
                                reinterpret_cast<void **>(&originalGetMove)},
                         Target{"CommandTriggerUtils", "TryGetTriggerCommand", 2,
                                reinterpret_cast<void *>(&trigger), reinterpret_cast<void **>(&originalTrigger)}}) {
            void *code = methodPointer("GameLogicAssembly.dll", t.klass, t.method, t.params);
            std::string why = live::hook(code, t.replacement, t.original);
            if (!why.empty()) {
                throw std::runtime_error(std::string("can't hook ") + t.klass + "." + t.method + ": " + why);
            }
            say("hooked %s.%s at %p (%s + 0x%lx)", t.klass, t.method, code, info.dli_fname,
                static_cast<unsigned long>(reinterpret_cast<char *>(code) - static_cast<char *>(info.dli_fbase)));
        }
        // the app's frame, for watching its game between decisions: without
        // it (the oracle standing in has no frames) only decisions catch up
        try {
            void *code = methodPointer("PolytopiaAssembly.dll", "GameManager", "Update", 0);
            std::string why = live::hook(code, reinterpret_cast<void *>(&update),
                                         reinterpret_cast<void **>(&originalUpdate));
            say(why.empty() ? "hooked GameManager.Update" : "GameManager.Update not hooked: %s", why.c_str());
        } catch (const std::exception &e) {
            say("GameManager.Update not hooked: %s", e.what());
        }
        std::thread(acceptLoop).detach();
    } catch (const std::exception &e) {
        say("not hooked, the app plays as always: %s", e.what());
    }
}

int init(const char *domain) {
    int result = originalInit(domain);
    if (result) {
        afterInit();
    }
    return result;
}

int initUtf16(const char16_t *domain) {
    int result = originalInitUtf16(domain);
    if (result) {
        afterInit();
    }
    return result;
}

// An exported symbol's address in a loaded image, from its symbol table,
// without asking dyld (which is busy loading it)
void *symbolIn(const mach_header_64 *header, intptr_t slide, const char *name) {
    const auto *command = reinterpret_cast<const load_command *>(header + 1);
    const symtab_command *symtab = nullptr;
    const segment_command_64 *linkedit = nullptr;
    for (uint32_t i = 0; i < header->ncmds; i++) {
        if (command->cmd == LC_SYMTAB) {
            symtab = reinterpret_cast<const symtab_command *>(command);
        } else if (command->cmd == LC_SEGMENT_64 &&
                   std::strcmp(reinterpret_cast<const segment_command_64 *>(command)->segname, "__LINKEDIT") == 0) {
            linkedit = reinterpret_cast<const segment_command_64 *>(command);
        }
        command = reinterpret_cast<const load_command *>(reinterpret_cast<const char *>(command) + command->cmdsize);
    }
    if (symtab == nullptr || linkedit == nullptr) {
        return nullptr;
    }
    // __LINKEDIT's file offsets, where it's mapped
    uintptr_t base = static_cast<uintptr_t>(slide) + linkedit->vmaddr - linkedit->fileoff;
    const auto *symbols = reinterpret_cast<const nlist_64 *>(base + symtab->symoff);
    const char *strings = reinterpret_cast<const char *>(base + symtab->stroff);
    for (uint32_t i = 0; i < symtab->nsyms; i++) {
        const nlist_64 &s = symbols[i];
        if ((s.n_type & N_TYPE) == N_SECT && std::strcmp(strings + s.n_un.n_strx, name) == 0) {
            return reinterpret_cast<void *>(s.n_value + static_cast<uintptr_t>(slide));
        }
    }
    return nullptr;
}

// whether an image is the game's library, by its own install name
bool isGameLibrary(const mach_header_64 *header) {
    if (header->magic != MH_MAGIC_64 || header->filetype != MH_DYLIB) {
        return false;
    }
    const auto *command = reinterpret_cast<const load_command *>(header + 1);
    for (uint32_t i = 0; i < header->ncmds; i++) {
        if (command->cmd == LC_ID_DYLIB) {
            const auto *id = reinterpret_cast<const dylib_command *>(command);
            std::string name = reinterpret_cast<const char *>(command) + id->dylib.name.offset;
            const std::string suffix = "GameAssembly.dylib";
            return name.size() >= suffix.size() &&
                   name.compare(name.size() - suffix.size(), suffix.size(), suffix) == 0;
        }
        command = reinterpret_cast<const load_command *>(reinterpret_cast<const char *>(command) + command->cmdsize);
    }
    return false;
}

void imageAdded(const mach_header *header, intptr_t slide) {
    const auto *h = reinterpret_cast<const mach_header_64 *>(header);
    if (originalInit != nullptr || !isGameLibrary(h)) {
        return;
    }
    void *initCode = symbolIn(h, slide, "_il2cpp_init");
    if (initCode == nullptr) {
        return;  // not the game's library
    }
    std::string why = live::hook(initCode, reinterpret_cast<void *>(&init),
                                 reinterpret_cast<void **>(&originalInit));
    if (!why.empty()) {
        say("can't hook il2cpp_init: %s", why.c_str());
        return;
    }
    gameLibrary = header;
    if (void *utf16 = symbolIn(h, slide, "_il2cpp_init_utf16")) {
        why = live::hook(utf16, reinterpret_cast<void *>(&initUtf16),
                         reinterpret_cast<void **>(&originalInitUtf16));
        if (!why.empty()) {
            say("can't hook il2cpp_init_utf16: %s", why.c_str());
        }
    }
    say("waiting for the app to start the runtime");
}

__attribute__((constructor)) void loaded() {
    say("stockNavalon live loaded (pid %d)", getpid());
    _dyld_register_func_for_add_image(imageAdded);
}

} // namespace
