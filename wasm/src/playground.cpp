/**
 * Luau Playground WASM Bindings
 *
 * Provides both CODE EXECUTION and ANALYSIS capabilities for the playground.
 * - Execution: compile and run Luau code, capturing print() output
 * - Analysis: type checking, diagnostics, autocomplete, hover
 */

#include <string>
#include <string_view>
#include <vector>
#include <sstream>
#include <memory>
#include <optional>
#include <unordered_map>
#include <cmath>
#include <cstring>
#include <cstdlib>

// Luau headers
#include "Luau/Ast.h"
#include "Luau/AstQuery.h"
#include "Luau/Autocomplete.h"
#include "Luau/BuiltinDefinitions.h"
#include "Luau/BytecodeBuilder.h"
#include "Luau/CodeGen.h"
#include "Luau/Common.h"
#include "Luau/Compiler.h"
#include "Luau/Config.h"
#include "Luau/Frontend.h"
#include "Luau/Linter.h"
#include "Luau/Module.h"
#include "Luau/ModuleResolver.h"
#include "Luau/Parser.h"
#include "Luau/Require.h"
#include "Luau/Scope.h"
#include "Luau/ToString.h"
#include "Luau/TypeInfer.h"

// this is defined in a unit we exclude in our build system, so I guess we can do this.
LUAU_FASTFLAGVARIABLE(LuauCodegenProtectData)

// Luau VM headers
#include "lua.h"
#include "lualib.h"
#include "luacode.h"

#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#define EXPORT extern "C" EMSCRIPTEN_KEEPALIVE
#else
#define EXPORT extern "C"
#endif

// ============================================================================
// JSON Helpers
// ============================================================================

namespace json {
    std::string escape(const std::string& s) {
        std::string result;
        result.reserve(s.size());
        for (char c : s) {
            switch (c) {
                case '"': result += "\\\""; break;
                case '\\': result += "\\\\"; break;
                case '\n': result += "\\n"; break;
                case '\r': result += "\\r"; break;
                case '\t': result += "\\t"; break;
                default:
                    if (static_cast<unsigned char>(c) < 32) {
                        char buf[8];
                        snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned char>(c));
                        result += buf;
                    } else {
                        result += c;
                    }
            }
        }
        return result;
    }

    std::string string(const std::string& s) {
        return "\"" + escape(s) + "\"";
    }

    std::string number(int n) {
        return std::to_string(n);
    }

    std::string boolean(bool b) {
        return b ? "true" : "false";
    }
}

// ============================================================================
// Global State
// ============================================================================

static std::string g_resultBuffer;
static std::string g_outputBuffer;

// Module storage for require support
static std::unordered_map<std::string, std::string> g_modules;

const char* setResult(std::string result) {
    g_resultBuffer = std::move(result);
    return g_resultBuffer.c_str();
}

// ============================================================================
// Execution: Luau VM
// ============================================================================

static void serializeValueToJson(lua_State* L, int idx, std::string& out, std::vector<const void*>& seen);

static void serializeTableToJson(lua_State* L, int idx, std::string& out, std::vector<const void*>& seen) {
    if (idx < 0) idx = lua_gettop(L) + idx + 1;
    
    const void* ptr = lua_topointer(L, idx);
    for (const void* seenPtr : seen) {
        if (seenPtr == ptr) {
            out += "{\"type\":\"circular\"}";
            return;
        }
    }
    seen.push_back(ptr);
    
    bool hasElements = false;
    bool isArray = true;
    int arrayIndex = 1;
    
    lua_pushnil(L);
    while (lua_next(L, idx) != 0) {
        hasElements = true;
        if (!lua_isnumber(L, -2) || lua_tonumber(L, -2) != arrayIndex) {
            isArray = false;
        }
        arrayIndex++;
        lua_pop(L, 1);
    }
    
    out += "{\"type\":\"table\",\"isArray\":";
    out += isArray ? "true" : "false";
    out += ",\"value\":";
    
    if (!hasElements) {
        out += isArray ? "[]" : "{}";
        out += "}";
        seen.pop_back();
        return;
    }
    
    if (isArray) {
        out += "[";
        bool first = true;
        lua_pushnil(L);
        while (lua_next(L, idx) != 0) {
            if (!first) out += ",";
            first = false;
            serializeValueToJson(L, -1, out, seen);
            lua_pop(L, 1);
        }
        out += "]";
    } else {
        out += "{";
        bool first = true;
        lua_pushnil(L);
        while (lua_next(L, idx) != 0) {
            if (!first) out += ",";
            first = false;
            
            int keyType = lua_type(L, -2);
            std::string keyStr;
            if (keyType == LUA_TSTRING) {
                keyStr = lua_tostring(L, -2);
            } else if (keyType == LUA_TNUMBER) {
                keyStr = std::to_string(static_cast<long long>(lua_tonumber(L, -2)));
            } else {
                size_t len;
                const char* s = luaL_tolstring(L, -2, &len);
                if (s) keyStr = std::string(s, len);
                lua_pop(L, 1);
            }
            
            out += json::string(keyStr);
            out += ":";
            serializeValueToJson(L, -1, out, seen);
            lua_pop(L, 1);
        }
        out += "}";
    }
    
    out += "}";
    seen.pop_back();
}

static void serializeValueToJson(lua_State* L, int idx, std::string& out, std::vector<const void*>& seen) {
    switch (lua_type(L, idx)) {
        case LUA_TNIL:
            out += "{\"type\":\"nil\"}";
            break;
        case LUA_TBOOLEAN:
            out += "{\"type\":\"boolean\",\"value\":";
            out += lua_toboolean(L, idx) ? "true" : "false";
            out += "}";
            break;
        case LUA_TNUMBER: {
            double num = lua_tonumber(L, idx);
            out += "{\"type\":\"number\",\"value\":";
            // Handle special float values that aren't valid JSON
            if (std::isnan(num)) {
                out += "\"nan\"";
            } else if (std::isinf(num)) {
                out += num > 0 ? "\"inf\"" : "\"-inf\"";
            } else if (num == static_cast<double>(static_cast<long long>(num))) {
                out += std::to_string(static_cast<long long>(num));
            } else {
                char buf[64];
                snprintf(buf, sizeof(buf), "%.14g", num);
                out += buf;
            }
            out += "}";
            break;
        }
        case LUA_TSTRING: {
            size_t len;
            const char* s = lua_tolstring(L, idx, &len);
            out += "{\"type\":\"string\",\"value\":";
            out += json::string(std::string(s, len));
            out += "}";
            break;
        }
        case LUA_TTABLE:
            serializeTableToJson(L, idx, out, seen);
            break;
        case LUA_TFUNCTION:
            out += "{\"type\":\"function\"}";
            break;
        case LUA_TUSERDATA:
        case LUA_TLIGHTUSERDATA:
            out += "{\"type\":\"userdata\"}";
            break;
        case LUA_TTHREAD:
            out += "{\"type\":\"thread\"}";
            break;
        case LUA_TVECTOR: {
            const float* v = lua_tovector(L, idx);
            if (v) {
                out += "{\"type\":\"vector\",\"value\":[";
                char buf[64];
                for (int i = 0; i < LUA_VECTOR_SIZE; i++) {
                    if (i > 0) out += ",";
                    if (std::isnan(v[i])) {
                        out += "\"nan\"";
                    } else if (std::isinf(v[i])) {
                        out += v[i] > 0 ? "\"inf\"" : "\"-inf\"";
                    } else {
                        snprintf(buf, sizeof(buf), "%.7g", v[i]);
                        out += buf;
                    }
                }
                out += "]}";
            } else {
                out += "{\"type\":\"vector\",\"value\":[0,0,0]}";
            }
            break;
        }
        case LUA_TBUFFER: {
            size_t len = 0;
            lua_tobuffer(L, idx, &len);
            out += "{\"type\":\"buffer\",\"size\":";
            out += std::to_string(len);
            out += "}";
            break;
        }
        default:
            out += "{\"type\":\"nil\"}";
            break;
    }
}

static std::vector<std::string> g_printCalls;

static int playgroundPrint(lua_State* L) {
    int n = lua_gettop(L);
    
    std::string valuesJson = "[";
    for (int i = 1; i <= n; i++) {
        if (i > 1) valuesJson += ",";
        std::vector<const void*> seen;
        serializeValueToJson(L, i, valuesJson, seen);
    }
    valuesJson += "]";
    g_printCalls.push_back(valuesJson);
    
    // Plain text fallback
    std::string line;
    
    for (int i = 1; i <= n; i++) {
        size_t len;
        const char* s = luaL_tolstring(L, i, &len);
        if (s) {
            if (i > 1) line += "\t";
            line += std::string(s, len);
        }
        lua_pop(L, 1);
    }
    
    if (!g_outputBuffer.empty()) {
        g_outputBuffer += "\n";
    }
    g_outputBuffer += line;
    
    return 0;
}

// Normalize module names for the flat playground filesystem.
static std::string normalizeModulePath(const std::string& path) {
    std::string result = path;
    
    // Remove leading ./
    while (result.length() >= 2 && result[0] == '.' && result[1] == '/') {
        result = result.substr(2);
    }
    
    // Remove leading /
    while (!result.empty() && result[0] == '/') {
        result = result.substr(1);
    }
    
    return result;
}

struct PlaygroundRequireContext {
    std::string currentModule;
};

enum class ModuleLookupStatus {
    Found,
    NotFound,
    Ambiguous,
};

struct ModuleLookupResult {
    ModuleLookupStatus status;
    std::string moduleName;
};

static bool hasExplicitModuleExtension(const std::string& path) {
    return path.size() >= 5 && path.compare(path.size() - 5, 5, ".luau") == 0 ||
           path.size() >= 4 && path.compare(path.size() - 4, 4, ".lua") == 0;
}

// Resolve a module path in a flat filesystem (no directories, no aliases).
static ModuleLookupResult findFlatModule(const std::string& moduleName) {
    std::string normalized = normalizeModulePath(moduleName);
    if (normalized.empty())
        return {ModuleLookupStatus::NotFound, ""};

    // Flat filesystem: slash-separated module names are unsupported.
    if (normalized.find('/') != std::string::npos)
        return {ModuleLookupStatus::NotFound, ""};

    const bool hasExact = g_modules.find(normalized) != g_modules.end();

    if (hasExplicitModuleExtension(normalized))
        return hasExact ? ModuleLookupResult{ModuleLookupStatus::Found, normalized}
                        : ModuleLookupResult{ModuleLookupStatus::NotFound, ""};

    const bool hasLuau = g_modules.find(normalized + ".luau") != g_modules.end();
    const bool hasLua = g_modules.find(normalized + ".lua") != g_modules.end();

    int matches = 0;
    std::string winner;
    auto record = [&](const std::string& candidate) {
        matches++;
        winner = candidate;
    };

    if (hasExact)
        record(normalized);
    if (hasLuau)
        record(normalized + ".luau");
    if (hasLua)
        record(normalized + ".lua");

    if (matches == 0)
        return {ModuleLookupStatus::NotFound, ""};
    if (matches > 1)
        return {ModuleLookupStatus::Ambiguous, ""};

    return {ModuleLookupStatus::Found, winner};
}

static luarequire_WriteResult writeRequireString(const std::string& value, char* buffer, size_t bufferSize, size_t* sizeOut) {
    size_t nullTerminatedSize = value.size() + 1;
    if (bufferSize < nullTerminatedSize) {
        *sizeOut = nullTerminatedSize;
        return WRITE_BUFFER_TOO_SMALL;
    }

    *sizeOut = nullTerminatedSize;
    memcpy(buffer, value.c_str(), nullTerminatedSize);
    return WRITE_SUCCESS;
}

static bool requireIsAllowed(lua_State* L, void* ctx, const char* requirerChunkname) {
    (void)L;
    (void)ctx;

    return requirerChunkname && requirerChunkname[0] == '=';
}

static luarequire_NavigateResult requireReset(lua_State* L, void* ctx, const char* requirerChunkname) {
    (void)L;

    auto* requireCtx = static_cast<PlaygroundRequireContext*>(ctx);
    if (!requireCtx || !requirerChunkname || requirerChunkname[0] != '=')
        return NAVIGATE_NOT_FOUND;

    requireCtx->currentModule = normalizeModulePath(requirerChunkname + 1);
    return requireCtx->currentModule.empty() ? NAVIGATE_NOT_FOUND : NAVIGATE_SUCCESS;
}

static luarequire_NavigateResult requireJumpToAlias(lua_State* L, void* ctx, const char* path) {
    (void)L;
    (void)ctx;
    (void)path;
    return NAVIGATE_NOT_FOUND;
}

static luarequire_NavigateResult requireToParent(lua_State* L, void* ctx) {
    (void)L;

    auto* requireCtx = static_cast<PlaygroundRequireContext*>(ctx);
    if (!requireCtx || requireCtx->currentModule.empty())
        return NAVIGATE_NOT_FOUND;

    requireCtx->currentModule.clear();
    return NAVIGATE_SUCCESS;
}

static luarequire_NavigateResult requireToChild(lua_State* L, void* ctx, const char* name) {
    (void)L;

    auto* requireCtx = static_cast<PlaygroundRequireContext*>(ctx);
    if (!requireCtx || !name || !*name)
        return NAVIGATE_NOT_FOUND;

    // Flat filesystem: navigating "down" from a file implies directories, which are unsupported.
    if (!requireCtx->currentModule.empty())
        return NAVIGATE_NOT_FOUND;

    ModuleLookupResult lookup = findFlatModule(name);
    if (lookup.status == ModuleLookupStatus::Ambiguous)
        return NAVIGATE_AMBIGUOUS;
    if (lookup.status != ModuleLookupStatus::Found)
        return NAVIGATE_NOT_FOUND;

    requireCtx->currentModule = std::move(lookup.moduleName);
    return NAVIGATE_SUCCESS;
}

static bool requireIsModulePresent(lua_State* L, void* ctx) {
    (void)L;

    auto* requireCtx = static_cast<PlaygroundRequireContext*>(ctx);
    if (!requireCtx)
        return false;

    ModuleLookupResult lookup = findFlatModule(requireCtx->currentModule);
    return lookup.status == ModuleLookupStatus::Found;
}

static luarequire_WriteResult requireGetChunkname(lua_State* L, void* ctx, char* buffer, size_t bufferSize, size_t* sizeOut) {
    (void)L;

    auto* requireCtx = static_cast<PlaygroundRequireContext*>(ctx);
    if (!requireCtx)
        return WRITE_FAILURE;

    ModuleLookupResult lookup = findFlatModule(requireCtx->currentModule);
    if (lookup.status != ModuleLookupStatus::Found)
        return WRITE_FAILURE;

    return writeRequireString("=" + lookup.moduleName, buffer, bufferSize, sizeOut);
}

static luarequire_WriteResult requireGetLoadname(lua_State* L, void* ctx, char* buffer, size_t bufferSize, size_t* sizeOut) {
    (void)L;

    auto* requireCtx = static_cast<PlaygroundRequireContext*>(ctx);
    if (!requireCtx)
        return WRITE_FAILURE;

    ModuleLookupResult lookup = findFlatModule(requireCtx->currentModule);
    if (lookup.status != ModuleLookupStatus::Found)
        return WRITE_FAILURE;

    return writeRequireString(lookup.moduleName, buffer, bufferSize, sizeOut);
}

static luarequire_WriteResult requireGetCacheKey(lua_State* L, void* ctx, char* buffer, size_t bufferSize, size_t* sizeOut) {
    return requireGetLoadname(L, ctx, buffer, bufferSize, sizeOut);
}

static luarequire_ConfigStatus requireGetConfigStatus(lua_State* L, void* ctx) {
    (void)L;
    (void)ctx;
    return CONFIG_ABSENT;
}

static luarequire_WriteResult requireGetAlias(lua_State* L, void* ctx, const char* alias, char* buffer, size_t bufferSize, size_t* sizeOut) {
    (void)L;
    (void)ctx;
    (void)alias;
    (void)buffer;
    (void)bufferSize;
    (void)sizeOut;
    return WRITE_FAILURE;
}

static int requireLoad(lua_State* L, void* ctx, const char* path, const char* chunkname, const char* loadname) {
    (void)ctx;

    const std::string requested = loadname ? loadname : (path ? path : "");
    ModuleLookupResult lookup = findFlatModule(requested);
    if (lookup.status == ModuleLookupStatus::Ambiguous)
        luaL_error(L, "module '%s' is ambiguous", path ? path : requested.c_str());
    if (lookup.status != ModuleLookupStatus::Found)
        luaL_error(L, "module '%s' not found", path ? path : "<unknown>");

    auto it = g_modules.find(lookup.moduleName);
    if (it == g_modules.end())
        luaL_error(L, "module '%s' not found", path ? path : "<unknown>");

    const std::string& source = it->second;

    size_t bytecodeSize = 0;
    char* bytecode = luau_compile(source.c_str(), source.size(), nullptr, &bytecodeSize);
    if (!bytecode) {
        luaL_error(L, "failed to compile module '%s'", path ? path : lookup.moduleName.c_str());
        return 0;
    }

    // Modules run in their own sandboxed thread so globals don't leak
    // between modules and callers.
    lua_State* mainThread = lua_mainthread(L);
    lua_State* moduleThread = lua_newthread(mainThread);
    luaL_sandboxthread(moduleThread);

    std::string fallbackChunkname = "=" + lookup.moduleName;
    const char* effectiveChunkname = chunkname ? chunkname : fallbackChunkname.c_str();
    int loadResult = luau_load(moduleThread, effectiveChunkname, bytecode, bytecodeSize, 0);
    free(bytecode);

    if (loadResult != 0) {
        const char* errMsg = lua_tostring(moduleThread, -1);
        std::string error = errMsg ? errMsg : "failed to load module";
        lua_pop(mainThread, 1); // pop thread from main stack
        luaL_error(L, "error loading module '%s': %s", path ? path : lookup.moduleName.c_str(), error.c_str());
        return 0;
    }

    // Execute the module in the thread.
    int callResult = lua_resume(moduleThread, L, 0);
    if (callResult != 0) {
        const char* errMsg = lua_tostring(moduleThread, -1);
        std::string error = errMsg ? errMsg : "unknown module error";
        lua_pop(mainThread, 1); // pop thread from main stack
        if (callResult == LUA_YIELD) {
            luaL_error(L, "module '%s' yielded unexpectedly", path ? path : lookup.moduleName.c_str());
        } else {
            luaL_error(L, "error running module '%s': %s", path ? path : lookup.moduleName.c_str(), error.c_str());
        }
        return 0;
    }

    // Return first module result (or nil if nothing was returned),
    // and remove the thread object from the caller stack.
    if (lua_gettop(moduleThread) > 0) {
        // Match lua_call(..., 1) semantics: keep only the first return value.
        lua_pushvalue(moduleThread, 1);
        lua_xmove(moduleThread, L, 1);
    } else {
        lua_pushnil(L);
    }
    lua_pop(mainThread, 1);

    return 1;
}

static void playgroundRequireConfigInit(luarequire_Configuration* config) {
    if (!config)
        return;

    config->is_require_allowed = requireIsAllowed;
    config->reset = requireReset;
    config->jump_to_alias = requireJumpToAlias;
    config->to_parent = requireToParent;
    config->to_child = requireToChild;
    config->is_module_present = requireIsModulePresent;
    config->get_chunkname = requireGetChunkname;
    config->get_loadname = requireGetLoadname;
    config->get_cache_key = requireGetCacheKey;
    // The playground has no alias/config filesystem; keep these callbacks inert.
    config->get_config_status = requireGetConfigStatus;
    config->get_alias = requireGetAlias;
    config->load = requireLoad;
}

// Error handler that generates stack traces
static int errorHandler(lua_State* L) {
    // Get the error message
    std::string errorMsg;
    
    if (lua_isstring(L, 1)) {
        const char* msg = lua_tostring(L, 1);
        errorMsg = msg ? msg : "unknown error";
    } else {
        // Try to convert to string
        const char* typeName = lua_typename(L, lua_type(L, 1));
        errorMsg = std::string("(error object is a ") + typeName + " value)";
    }
    
    // Build stack trace manually since Luau doesn't have luaL_traceback
    std::string trace = errorMsg;
    trace += "\nstack traceback:";
    
    lua_Debug ar;
    int level = 1;
    while (lua_getinfo(L, level, "sln", &ar)) {
        trace += "\n\t";
        if (ar.source) {
            trace += ar.source;
        }
        if (ar.currentline > 0) {
            trace += ":";
            trace += std::to_string(ar.currentline);
        }
        if (ar.name) {
            trace += " in function '";
            trace += ar.name;
            trace += "'";
        } else if (ar.what && strcmp(ar.what, "main") == 0) {
            trace += " in main chunk";
        } else if (ar.what && strcmp(ar.what, "C") == 0) {
            trace += " in C function";
        } else {
            trace += " in ?";
        }
        level++;
    }
    
    lua_pushstring(L, trace.c_str());
    return 1;
}

// Register sandbox globals
static void registerPlaygroundGlobals(lua_State* L, PlaygroundRequireContext* requireCtx) {
    // Open standard libraries FIRST
    luaL_openlibs(L);
    
    // THEN override print with our custom version that captures output
    lua_pushcfunction(L, playgroundPrint, "print");
    lua_setglobal(L, "print");
    
    // Use Luau's upstream require implementation with playground-specific navigation.
    luaopen_require(L, playgroundRequireConfigInit, requireCtx);

    // Mark builtin globals/libraries read-only and enable safeenv.
    luaL_sandbox(L);
}

static std::string getCodegenAssembly(
    const char* name,
    const std::string& bytecode,
    Luau::CodeGen::AssemblyOptions options,
    Luau::CodeGen::LoweringStats* stats
) {
    std::unique_ptr<lua_State, void (*)(lua_State*)> globalState(luaL_newstate(), lua_close);
    lua_State* L = globalState.get();

    if (luau_load(L, name, bytecode.data(), bytecode.size(), 0) == 0)
        return Luau::CodeGen::getAssembly(L, -1, options, stats);

    return "Error loading bytecode";
}

static void annotateInstruction(void* context, std::string& text, int fid, int instpos)
{
    Luau::BytecodeBuilder& bcb = *(Luau::BytecodeBuilder*)context;

    bcb.annotateInstruction(text, fid, instpos);
}

/**
 * Add a module that can be required.
 * Call this before luau_execute to set up modules.
 */
EXPORT void luau_add_module(const char* name, const char* source) {
    g_modules[name] = source;
}

/**
 * Clear all modules.
 */
EXPORT void luau_clear_modules() {
    g_modules.clear();
}

/**
 * Get list of available modules for autocomplete.
 * Returns: { "modules": ["name1", "name2", ...] }
 */
EXPORT const char* luau_get_modules() {
    std::ostringstream json;
    json << "{\"modules\":[";
    
    bool first = true;
    for (const auto& [name, _] : g_modules) {
        // Skip the main file
        if (name == "main" || name == "main.luau") continue;
        
        if (!first) json << ",";
        first = false;
        json << ::json::string(name);
    }
    
    json << "]}";
    return setResult(json.str());
}

static std::string buildPrintsJson() {
    std::string prints = "[";
    for (size_t i = 0; i < g_printCalls.size(); i++) {
        if (i > 0) prints += ",";
        prints += g_printCalls[i];
    }
    prints += "]";
    return prints;
}

/**
 * Execute Luau code and return the output as JSON.
 * Returns: { "success": bool, "output": string, "prints": [[LuauValue]], "error": string? }
 */
EXPORT const char* luau_execute(const char* code) {
    g_outputBuffer.clear();
    g_printCalls.clear();
    
    // Create a new Lua state
    std::unique_ptr<lua_State, decltype(&lua_close)> globalState(luaL_newstate(), lua_close);
    if (!globalState) {
        return setResult("{\"success\":false,\"output\":\"\",\"prints\":[],\"error\":\"Failed to create Lua state\"}");
    }
    PlaygroundRequireContext requireCtx;

    lua_State* GL = globalState.get();

    // Set up sandboxed globals and require callbacks.
    registerPlaygroundGlobals(GL, &requireCtx);

    // Execute user code in its own sandboxed script thread.
    lua_State* scriptThread = lua_newthread(GL);
    luaL_sandboxthread(scriptThread);
    
    // Push error handler FIRST (so it's at a fixed position)
    lua_pushcfunction(scriptThread, errorHandler, "errorHandler");
    int errHandlerIdx = lua_gettop(scriptThread);  // Should be 1
    
    // Compile the code
    size_t bytecodeSize = 0;
    char* bytecode = luau_compile(code, strlen(code), nullptr, &bytecodeSize);
    
    if (!bytecode) {
        return setResult("{\"success\":false,\"output\":\"\",\"prints\":[],\"error\":\"Compilation failed\"}");
    }
    
    // Load the bytecode (function goes on top of error handler)
    int loadResult = luau_load(scriptThread, "=main", bytecode, bytecodeSize, 0);
    free(bytecode);
    
    if (loadResult != 0) {
        const char* errMsg = lua_tostring(scriptThread, -1);
        std::string error = errMsg ? errMsg : "Failed to load bytecode";
        std::ostringstream result;
        result << "{\"success\":false,\"output\":" << json::string(g_outputBuffer);
        result << ",\"prints\":" << buildPrintsJson();
        result << ",\"error\":" << json::string(error) << "}";
        return setResult(result.str());
    }
    
    // Stack: [errorHandler, function]
    // Execute with error handler at position 1
    int callResult = 0;
    try {
        callResult = lua_pcall(scriptThread, 0, 0, errHandlerIdx);
    } catch (const std::exception& e) {
        std::ostringstream result;
        result << "{\"success\":false,\"output\":" << json::string(g_outputBuffer);
        result << ",\"prints\":" << buildPrintsJson();
        result << ",\"error\":" << json::string(std::string("C++ exception: ") + e.what()) << "}";
        return setResult(result.str());
    } catch (...) {
        std::ostringstream result;
        result << "{\"success\":false,\"output\":" << json::string(g_outputBuffer);
        result << ",\"prints\":" << buildPrintsJson();
        result << ",\"error\":\"Unknown C++ exception\"}";
        return setResult(result.str());
    }
    
    if (callResult != 0) {
        const char* errMsg = lua_tostring(scriptThread, -1);
        std::string error = errMsg ? errMsg : "Unknown runtime error";
        std::ostringstream result;
        result << "{\"success\":false,\"output\":" << json::string(g_outputBuffer);
        result << ",\"prints\":" << buildPrintsJson();
        result << ",\"error\":" << json::string(error) << "}";
        return setResult(result.str());
    }
    
    std::ostringstream result;
    result << "{\"success\":true,\"output\":" << json::string(g_outputBuffer);
    result << ",\"prints\":" << buildPrintsJson() << "}";
    return setResult(result.str());
}

/**
 * Dump bytecode as human-readable text.
 * @param code The Luau source code
 * @param optimizationLevel 0-2 (default 2)
 * @param debugLevel 0-2 (default 2)
 * @param outputFormat 0-3 (VM, IR, x64, arm64)
 * @param showRemarks Whether to include compiler remarks
 * Returns: { "success": bool, "bytecode": string, "error": string? }
 */
EXPORT const char* luau_dump_bytecode(const char* code, int optimizationLevel, int debugLevel, int outputFormat, bool showRemarks) {
    try {
        Luau::CompileOptions options;
        options.optimizationLevel = std::max(0, std::min(2, optimizationLevel));
        options.debugLevel = std::max(0, std::min(2, debugLevel));
        
        // Set up dump flags
        uint32_t dumpFlags = Luau::BytecodeBuilder::Dump_Code | Luau::BytecodeBuilder::Dump_Lines;
        if (options.debugLevel >= 2) {
            dumpFlags |= Luau::BytecodeBuilder::Dump_Locals;
        }
        if (showRemarks) {
            dumpFlags |= Luau::BytecodeBuilder::Dump_Remarks;
        }

        Luau::BytecodeBuilder bytecode;
        bytecode.setDumpFlags(dumpFlags);
        bytecode.setDumpSource(code);
        
        Luau::ParseOptions parseOptions;
        parseOptions.captureComments = true;
        
        Luau::compileOrThrow(bytecode, std::string(code), options, parseOptions);
        
        Luau::CodeGen::AssemblyOptions asmOptions;
        asmOptions.annotator = annotateInstruction;
        asmOptions.annotatorContext = &bytecode;

        std::string dump;

        switch (outputFormat)
        {
        case 0:
            dump = bytecode.dumpEverything();
            break;
        case 1:
            // Use X64_SystemV for IR since we're in WASM (Host won't work)
            asmOptions.target = Luau::CodeGen::AssemblyOptions::X64_SystemV;
            asmOptions.outputBinary = false;
            asmOptions.includeAssembly = false;
            asmOptions.includeIr = true;
            asmOptions.includeIrTypes = false;
            asmOptions.includeOutlinedCode = false;
            // Include top-level "cold" code (no loops) so playground shows output for all code, not just functions
            asmOptions.compilationOptions.flags = Luau::CodeGen::CodeGen_ColdFunctions;
            dump = getCodegenAssembly("main", bytecode.getBytecode(), asmOptions, nullptr);
            break;
        case 2:
            asmOptions.target = Luau::CodeGen::AssemblyOptions::X64_SystemV;
            asmOptions.outputBinary = false;
            asmOptions.includeAssembly = true;
            asmOptions.includeIr = true;
            asmOptions.includeIrTypes = false;
            asmOptions.includeOutlinedCode = false;
            asmOptions.compilationOptions.flags = Luau::CodeGen::CodeGen_ColdFunctions;
            dump = getCodegenAssembly("main", bytecode.getBytecode(), asmOptions, nullptr);
            break;
        case 3:
            asmOptions.target = Luau::CodeGen::AssemblyOptions::A64;
            asmOptions.outputBinary = false;
            asmOptions.includeAssembly = true;
            asmOptions.includeIr = true;
            asmOptions.includeIrTypes = false;
            asmOptions.includeOutlinedCode = false;
            asmOptions.compilationOptions.flags = Luau::CodeGen::CodeGen_ColdFunctions;
            dump = getCodegenAssembly("main", bytecode.getBytecode(), asmOptions, nullptr);
            break;

        default:
            break;
        }

        std::ostringstream result;
        result << "{\"success\":true,\"bytecode\":" << json::string(dump) << "}";
        return setResult(result.str());
    } catch (const Luau::CompileError& e) {
        std::ostringstream result;
        result << "{\"success\":false,\"bytecode\":\"\",\"error\":" << json::string(e.what()) << "}";
        return setResult(result.str());
    } catch (const std::exception& e) {
        std::ostringstream result;
        result << "{\"success\":false,\"bytecode\":\"\",\"error\":" << json::string(e.what()) << "}";
        return setResult(result.str());
    }
}

// ============================================================================
// Analysis: Type Checking and IDE Features
// ============================================================================

// Simple multi-file resolver for the playground
class PlaygroundFileResolver : public Luau::FileResolver {
public:
    std::unordered_map<std::string, std::string> sources;
    
    // Resolve a require path using strict flat-playground semantics.
    std::pair<bool, std::string> resolveRequirePath(const std::string& path) const {
        // No aliasing in playground.
        if (!path.empty() && path[0] == '@')
            return {false, ""};

        // Require-by-string must be explicit. Flat filesystem supports only ./foo...
        if (path.rfind("./", 0) != 0)
            return {false, ""};

        std::string normalized = normalizeModulePath(path);
        if (normalized.empty())
            return {false, ""};

        // Flat filesystem: nested paths are unsupported.
        if (normalized.find('/') != std::string::npos)
            return {false, ""};

        const bool hasExact = sources.count(normalized) > 0;

        if (hasExplicitModuleExtension(normalized))
            return hasExact ? std::pair<bool, std::string>{true, normalized}
                            : std::pair<bool, std::string>{false, ""};

        const bool hasLuau = sources.count(normalized + ".luau") > 0;
        const bool hasLua = sources.count(normalized + ".lua") > 0;

        int matches = 0;
        std::string winner;
        auto record = [&](const std::string& candidate) {
            matches++;
            winner = candidate;
        };

        if (hasExact)
            record(normalized);
        if (hasLuau)
            record(normalized + ".luau");
        if (hasLua)
            record(normalized + ".lua");

        if (matches == 1)
            return {true, winner};

        // No match or ambiguous match: leave unresolved and let checker report.
        return {false, ""};
    }

    // Resolve a module name that the Frontend asks to load.
    // This must not apply require-path syntax rules; module names are already canonicalized.
    std::pair<bool, std::string> resolveSourceName(const std::string& name) const {
        auto it = sources.find(name);
        if (it != sources.end())
            return {true, name};

        std::string normalized = normalizeModulePath(name);
        if (normalized != name && sources.find(normalized) != sources.end())
            return {true, normalized};

        return {false, ""};
    }
    
    std::optional<Luau::SourceCode> readSource(const Luau::ModuleName& name) override {
        auto [found, resolvedName] = resolveSourceName(name);
        if (found) {
            auto it = sources.find(resolvedName);
            if (it != sources.end()) {
                return Luau::SourceCode{it->second, Luau::SourceCode::Module};
            }
        }
        return std::nullopt;
    }

    std::optional<Luau::ModuleInfo> resolveModule(
        const Luau::ModuleInfo* context, 
        Luau::AstExpr* node,
        const Luau::TypeCheckLimits& limits
    ) override {
        (void)context;
        (void)limits;

        if (auto* expr = node->as<Luau::AstExprConstantString>()) {
            std::string path(expr->value.data, expr->value.size);

            auto [found, resolvedName] = resolveRequirePath(path);
            if (found)
                return Luau::ModuleInfo{resolvedName};

            // Return unresolved-but-named module info so strict mode reports Unknown require with path context.
            return Luau::ModuleInfo{path};
        }
        return std::nullopt;
    }

    std::string getHumanReadableModuleName(const Luau::ModuleName& name) const override {
        return name;
    }
};

class PlaygroundConfigResolver : public Luau::ConfigResolver {
public:
    Luau::Config config;

    const Luau::Config& getConfig(
        const Luau::ModuleName& name,
        const Luau::TypeCheckLimits& limits
    ) const override {
        return config;
    }
};

// Simple set of functions for transforming diagnostic information into a JSON format and pushing it to a string stream
namespace diagnostic {
    enum class DiagnosticSeverity {
        Error,
        Warning,
        Information,
    };

    constexpr std::string_view DiagnosticSeverity_toString(DiagnosticSeverity s) {
        switch (s) {
            case DiagnosticSeverity::Error: return "error";
            case DiagnosticSeverity::Warning: return "warning";
            case DiagnosticSeverity::Information: return "info";
            default: return "error";
        }
    }

    void pushTypeErrorDiagnostic(std::ostringstream& json, const Luau::TypeError& err) {
        json << "{";
        json << "\"kind\":\"error\",";
        json << "\"type\":\"" << (Luau::get_if<Luau::SyntaxError>(&err.data) ? "SyntaxError" : "TypeError") << "\",";
        json << "\"code\":" << err.code() << ",";
        json << "\"severity\":\"error\",";
        json << "\"moduleName\":" << ::json::string(err.moduleName) << ",";
        json << "\"message\":" << ::json::string(Luau::toString(err)) << ",";
        json << "\"startLine\":" << err.location.begin.line << ",";
        json << "\"startCol\":" << err.location.begin.column << ",";
        json << "\"endLine\":" << err.location.end.line << ",";
        json << "\"endCol\":" << err.location.end.column;
        json << "}";
    }

    void pushLintDiagnostic(std::ostringstream& json, const Luau::LintWarning& lint, DiagnosticSeverity severity) {
        std::string lintName = Luau::LintWarning::getName(lint.code);

        json << "{";
        json << "\"kind\":\"lint\",";
        json << "\"type\":" << ::json::string(lintName) << ",";
        json << "\"code\":" << lint.code << ",";
        json << "\"severity\":\"" << DiagnosticSeverity_toString(severity) << "\",";
        json << "\"message\":" << ::json::string(lint.text) << ",";
        json << "\"startLine\":" << lint.location.begin.line << ",";
        json << "\"startCol\":" << lint.location.begin.column << ",";
        json << "\"endLine\":" << lint.location.end.line << ",";
        json << "\"endCol\":" << lint.location.end.column;
        json << "}";
    }
}

// Global analysis state
static std::unique_ptr<PlaygroundFileResolver> g_fileResolver;
static std::unique_ptr<PlaygroundConfigResolver> g_configResolver;
static std::unique_ptr<Luau::Frontend> g_frontend;

// Global configuration
static Luau::Mode g_mode = Luau::Mode::Nonstrict;
static bool g_useNewSolver = true;
static Luau::LintOptions g_lintOptions;

static std::unordered_map<std::string, std::string> parseSerializedFastFlags(std::string_view serializedFlags) {
    std::unordered_map<std::string, std::string> fastFlags;

    while (!serializedFlags.empty()) {
        size_t newline = serializedFlags.find('\n');
        std::string_view line = newline == std::string_view::npos
            ? serializedFlags
            : serializedFlags.substr(0, newline);

        if (size_t separator = line.find('='); separator != std::string_view::npos) {
            fastFlags.emplace(
                std::string(line.substr(0, separator)),
                std::string(line.substr(separator + 1))
            );
        }

        if (newline == std::string_view::npos)
            break;

        serializedFlags.remove_prefix(newline + 1);
    }

    return fastFlags;
}

static void registerFastFlags(std::unordered_map<std::string, std::string>& fastFlags) {
    bool hasChanged = false;

    for (Luau::FValue<bool>* flag = Luau::FValue<bool>::list; flag; flag = flag->next) {
        auto it = fastFlags.find(flag->name);
        if (it == fastFlags.end())
            continue;

        bool& current = flag->value;
        bool previous = current;
        if (it->second == "true" || it->second == "True")
            current = true;
        else if (it->second == "false" || it->second == "False")
            current = false;

        if (previous != current)
            hasChanged = true;

        fastFlags.erase(it);
    }

    for (Luau::FValue<int>* flag = Luau::FValue<int>::list; flag; flag = flag->next) {
        auto it = fastFlags.find(flag->name);
        if (it == fastFlags.end())
            continue;

        int& current = flag->value;
        int previous = current;
        try {
            current = std::stoi(it->second);
        } catch (...) {
        }

        if (previous != current)
            hasChanged = true;

        fastFlags.erase(it);
    }

    // Rebuild frontend in-case anything was modified by the set flags
    if (hasChanged && g_frontend) {
        Luau::FrontendOptions previousOptions = g_frontend->options;

        g_frontend = std::make_unique<Luau::Frontend>(
            g_useNewSolver ? Luau::SolverMode::New : Luau::SolverMode::Old,
            g_fileResolver.get(),
            g_configResolver.get(),
            previousOptions
        );
        
        // Re-register built-in types
        Luau::registerBuiltinGlobals(*g_frontend, g_frontend->globals, false);
        Luau::freeze(g_frontend->globals.globalTypes);
        
        Luau::registerBuiltinGlobals(*g_frontend, g_frontend->globalsForAutocomplete, true);
        Luau::freeze(g_frontend->globalsForAutocomplete.globalTypes);
    }
}

static std::vector<Luau::LintWarning::Code> parseSerializedLints(std::string_view serializedLints) {
    std::vector<Luau::LintWarning::Code> lints;

    while (!serializedLints.empty()) {
        size_t comma = serializedLints.find(',');
        std::string_view enabledLint = comma == std::string_view::npos
            ? serializedLints
            : serializedLints.substr(0, comma);

        int lintCode = 0;
        for (char c : enabledLint) {
            if (c < '0' || c > '9' || lintCode > Luau::LintWarning::Code::Code__Count) {
                lintCode = 0;
                break;
            }
            lintCode = lintCode * 10 + (c - '0');
        }

        // Ensure valid lint code, note that 0 is valid but will not define any behaviour within the linter
        if (lintCode > 0 && lintCode < Luau::LintWarning::Code::Code__Count)
            lints.push_back((Luau::LintWarning::Code)lintCode);

        if (comma == std::string_view::npos)
            break;

        serializedLints.remove_prefix(comma + 1);
    }

    return lints;
}

static void ensureAnalysisInit() {
    if (g_frontend) return;
    
    g_fileResolver = std::make_unique<PlaygroundFileResolver>();
    g_configResolver = std::make_unique<PlaygroundConfigResolver>();
    
    // Apply mode setting
    g_configResolver->config.mode = g_mode;
    
    Luau::FrontendOptions options;
    options.retainFullTypeGraphs = true;
    options.runLintChecks = true;
    options.enabledLintWarnings = g_lintOptions;
    
    g_frontend = std::make_unique<Luau::Frontend>(
        g_useNewSolver ? Luau::SolverMode::New : Luau::SolverMode::Old,
        g_fileResolver.get(),
        g_configResolver.get(),
        options
    );
    
    // Register built-in types
    Luau::registerBuiltinGlobals(*g_frontend, g_frontend->globals, false);
    Luau::freeze(g_frontend->globals.globalTypes);
    
    Luau::registerBuiltinGlobals(*g_frontend, g_frontend->globalsForAutocomplete, true);
    Luau::freeze(g_frontend->globalsForAutocomplete.globalTypes);
}

/**
 * Set the type checking mode.
 * @param mode 0 = Nonstrict, 1 = Strict, 2 = NoCheck
 */
EXPORT void luau_set_mode(int mode) {
    switch (mode) {
        case 0:
            g_mode = Luau::Mode::Nonstrict;
            break;
        case 1:
            g_mode = Luau::Mode::Strict;
            break;
        case 2:
            g_mode = Luau::Mode::NoCheck;
            break;
        default:
            g_mode = Luau::Mode::Nonstrict;
            break;
    }
    
    // Update existing config resolver if initialized
    if (g_configResolver) {
        g_configResolver->config.mode = g_mode;
    }
    
    // Mark all files dirty to re-analyze with new mode
    if (g_frontend && g_fileResolver) {
        for (const auto& [name, _] : g_fileResolver->sources) {
            g_frontend->markDirty(name);
        }
    }
}

/**
 * Set the solver mode.
 * @param useNew true = New solver, false = Old solver
 */
EXPORT void luau_set_solver(bool useNew) {
    g_useNewSolver = useNew;
    
    // Reset frontend to apply new solver (solver mode is set at initialization)
    if (g_frontend) {
        if (g_useNewSolver) {
            g_frontend->useNewLuauSolver.store(Luau::SolverMode::New);
        } else {
            g_frontend->useNewLuauSolver.store(Luau::SolverMode::Old);
        }
        
        // Mark all files dirty to re-analyze with new solver
        if (g_fileResolver) {
            for (const auto& [name, _] : g_fileResolver->sources) {
                g_frontend->markDirty(name);
            }
        }
    }
}

/**
 * Set enabled lints.
 * @param serializedLints A string serialized as lint codes separated by commas, such as: "1,2,3"
 */
EXPORT void luau_set_lints(const char* serializedLints) {
    if (!serializedLints)
        return;

    std::vector<Luau::LintWarning::Code> lints = parseSerializedLints(serializedLints);

    // Reset warningMask and enable the given lints
    g_lintOptions.warningMask = 0;
    for (auto lintCode : lints) {
        g_lintOptions.enableWarning(lintCode);
    }

    // Update existing config resolver if initialized and copy over the new LintOptions
    if (g_configResolver) {
        g_configResolver->config.enabledLint = g_lintOptions;
    }

    // Mark all files dirty to re-analyze with the given lints
    if (g_frontend) {
        // Also copy over to existing frontend options
        g_frontend->options.enabledLintWarnings = g_lintOptions;
        if (g_fileResolver) {
            for (const auto& [name, _] : g_fileResolver->sources) {
                g_frontend->markDirty(name);
            }
        }
    }
}

/**
 * Apply Luau fast flags/ints serialized as newline-delimited "Name=Value" entries.
 */
EXPORT void luau_set_fflags(const char* serializedFlags) {
    if (!serializedFlags || !*serializedFlags)
        return;

    auto fastFlags = parseSerializedFastFlags(serializedFlags);
    registerFastFlags(fastFlags);
}

/**
 * Set source for a file (for multi-file analysis).
 */
EXPORT void luau_set_source(const char* name, const char* source) {
    ensureAnalysisInit();
    g_fileResolver->sources[name] = source;
    g_frontend->markDirty(name);
    
    // Also add to modules for require
    g_modules[name] = source;
}

/**
 * Clear all analysis sources and analysis-side module names.
 */
EXPORT void luau_clear_sources() {
    ensureAnalysisInit();
    g_fileResolver->sources.clear();
    g_modules.clear();
    g_frontend->clear();
}

/**
 * Get diagnostics (type errors and lint warnings) for code.
 * Returns: { "diagnostics": [...] }
 */
EXPORT const char* luau_get_diagnostics(const char* code) {
    ensureAnalysisInit();
    
    g_fileResolver->sources["main"] = code;
    g_frontend->markDirty("main");
    
    // Check all dependency modules first so their types are available
    for (const auto& [name, _] : g_fileResolver->sources) {
        if (name != "main") {
            g_frontend->check(name);
        }
    }
    
    Luau::CheckResult result = g_frontend->check("main");
    
    std::ostringstream json;
    json << "{\"diagnostics\":[";
    
    // Push type errors to the string stream
    bool first = true;
    for (const auto& error : result.errors) {
        if (!first) json << ",";
        first = false;
        diagnostic::pushTypeErrorDiagnostic(json, error);
    }
    
    // Push lint errors and warnings to the string stream
    for (const auto& lint : result.lintResult.errors) {
        if (!first) json << ",";
        first = false;
        diagnostic::pushLintDiagnostic(json, lint, diagnostic::DiagnosticSeverity::Error);
    }

    for (const auto& lint : result.lintResult.warnings) {
        if (!first) json << ",";
        first = false;
        diagnostic::pushLintDiagnostic(json, lint, diagnostic::DiagnosticSeverity::Warning);
    }
    
    json << "]}";
    
    return setResult(json.str());
}

/**
 * Get autocomplete suggestions at position.
 * Returns: { "items": [...] }
 */
EXPORT const char* luau_autocomplete(const char* code, int line, int col) {
    ensureAnalysisInit();
    
    g_fileResolver->sources["main"] = code;
    g_frontend->markDirty("main");
    
    Luau::FrontendOptions opts;
    opts.retainFullTypeGraphs = true;
    opts.forAutocomplete = true;
    opts.runLintChecks = false;
    g_frontend->check("main", opts);
    
    Luau::Position position{static_cast<unsigned int>(line), static_cast<unsigned int>(col)};
    Luau::AutocompleteResult result = Luau::autocomplete(*g_frontend, "main", position, nullptr);
    
    std::ostringstream json;
    json << "{\"items\":[";
    
    bool first = true;
    for (const auto& [name, entry] : result.entryMap) {
        if (!first) json << ",";
        first = false;
        
        // Determine kind
        std::string kind = "variable";
        switch (entry.kind) {
            case Luau::AutocompleteEntryKind::Property: kind = "property"; break;
            case Luau::AutocompleteEntryKind::Keyword: kind = "keyword"; break;
            case Luau::AutocompleteEntryKind::String: kind = "constant"; break;
            case Luau::AutocompleteEntryKind::Type: kind = "type"; break;
            case Luau::AutocompleteEntryKind::Module: kind = "module"; break;
            default: break;
        }
        
        if (entry.type && Luau::get<Luau::FunctionType>(Luau::follow(*entry.type))) {
            kind = "function";
        }
        
        json << "{";
        json << "\"label\":" << ::json::string(name) << ",";
        json << "\"kind\":" << ::json::string(kind);
        
        if (entry.type) {
            json << ",\"detail\":" << ::json::string(Luau::toString(*entry.type));
        }
        
        json << ",\"deprecated\":" << ::json::boolean(entry.deprecated);
        json << "}";
    }
    
    json << "]}";
    return setResult(json.str());
}

/**
 * Get hover information at position.
 * Returns: { "content": string | null }
 */
EXPORT const char* luau_hover(const char* code, int line, int col) {
    ensureAnalysisInit();
    
    g_fileResolver->sources["main"] = code;
    g_frontend->markDirty("main");
    
    Luau::FrontendOptions opts;
    opts.retainFullTypeGraphs = true;
    opts.runLintChecks = false;
    g_frontend->check("main", opts);
    
    Luau::SourceModule* sourceModule = g_frontend->getSourceModule("main");
    
    // Resolve the checked module regardless of solver/forAutocomplete mode.
    // Prefer moduleResolver, then fall back to moduleResolverForAutocomplete.
    Luau::ModulePtr module = g_frontend->moduleResolver.getModule("main");
    if (!module)
        module = g_frontend->moduleResolverForAutocomplete.getModule("main");
    
    if (!sourceModule || !module) {
        return setResult("{\"content\":null}");
    }
    
    Luau::Position position{static_cast<unsigned int>(line), static_cast<unsigned int>(col)};
    Luau::ExprOrLocal exprOrLocal = Luau::findExprOrLocalAtPosition(*sourceModule, position);
    
    std::string typeStr;
    std::string name;
    
    // Derive a readable name if available (works for both expr and local)
    if (auto maybeName = exprOrLocal.getName())
    {
        if (maybeName->value)
            name = std::string(maybeName->value);
    }
    
    // Prefer local binding types when hovering locals (e.g., parameters, LHS of assignments)
    if (auto local = exprOrLocal.getLocal())
    {
        Luau::Symbol symbol(local);
        Luau::ScopePtr scope = Luau::findScopeAtPosition(*module, position);
        while (scope)
        {
            auto it = scope->bindings.find(symbol);
            if (it != scope->bindings.end())
            {
                typeStr = Luau::toString(it->second.typeId, Luau::ToStringOptions{true});
                break;
            }
            scope = scope->parent;
        }
    }

    // Otherwise (or if binding not found), use the canonical type at position
    if (typeStr.empty())
    {
        if (auto ty = Luau::findTypeAtPosition(*module, *sourceModule, position))
        {
            typeStr = Luau::toString(*ty, Luau::ToStringOptions{true});
        }
    }

    // Final fallback: show the expected type at position (e.g., from annotations)
    if (typeStr.empty())
    {
        if (auto expected = Luau::findExpectedTypeAtPosition(*module, *sourceModule, position))
        {
            typeStr = Luau::toString(*expected, Luau::ToStringOptions{true});
        }
    }
    
    if (typeStr.empty()) {
        return setResult("{\"content\":null}");
    }
    
    std::string markdown = "```luau\n";
    if (!name.empty()) {
        markdown += name + ": ";
    }
    markdown += typeStr + "\n```";
    
    std::ostringstream json;
    json << "{\"content\":" << ::json::string(markdown) << "}";
    return setResult(json.str());
}

/**
 * Get signature help at position.
 * Returns: { "signatures": [...] }
 */
EXPORT const char* luau_signature_help(const char* code, int line, int col) {
    // Simplified implementation - return empty for now
    return setResult("{\"signatures\":[]}");
}

/**
 * Get a list of all available Luau lints.
 */
EXPORT const char* luau_get_lints() {
    std::ostringstream json;
    json << "{\"lints\":[";

    bool first = true;
    for (int i = 1; i < Luau::LintWarning::Code::Code__Count; i++) {
        if (!first) json << ",";
        first = false;

        auto lintName = Luau::kWarningNames[i];

        json << "{\"name\":" << ::json::string(lintName) << ",";
        json << "\"code\":" << i << "}";
    }

    json << "]}";
    return setResult(json.str());
}

/**
 * Get a list of all available Luau FValues (FFlag and FInt, including their variations).
 */
EXPORT const char* luau_get_fflags() {
    std::ostringstream json;
    json << "{\"flags\":{";

    bool first = true;

    for (Luau::FValue<bool>* flag = Luau::FValue<bool>::list; flag; flag = flag->next) {
        if (!first) json << ",";
        first = false;

        json << ::json::string(flag->name) << ":" << ::json::boolean(flag->value);
    }

    for (Luau::FValue<int>* flag = Luau::FValue<int>::list; flag; flag = flag->next) {
        if (!first) json << ",";
        first = false;

        json << ::json::string(flag->name) << ":" << flag->value;
    }

    json << "}}";
    return setResult(json.str());
}
