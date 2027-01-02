// capi_config.cpp — Modern CPython 3.15 initialization APIs
// (PyStatus, PyWideStringList, PyPreConfig, PyConfig, Py_InitializeFromConfig).
#include "capi_internal.h"
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace capi {

struct CfgState {
    bool isolated = false;
    bool use_environment = true;
    std::vector<wchar_t *> owned_strs;
    std::vector<std::wstring> argv;
    std::wstring program_name;
    std::wstring pythonhome;
};

static std::mutex g_cfg_mu;
static std::unordered_map<const void *, CfgState> g_cfg_states;

static wchar_t *dup_wstr(const wchar_t *s) {
    if (!s)
        return nullptr;
    size_t n = wcslen(s);
    auto *p = (wchar_t *)malloc((n + 1) * sizeof(wchar_t));
    if (!p)
        return nullptr;
    memcpy(p, s, (n + 1) * sizeof(wchar_t));
    return p;
}

static wchar_t *utf8_to_wstr(const char *s) {
    if (!s)
        return nullptr;
    if (wchar_t *w = pyl::pyl_u8_to_wide(s, (uint32_t)strlen(s)))
        return w;
    size_t n = strlen(s);
    auto *p = (wchar_t *)malloc((n + 1) * sizeof(wchar_t));
    if (!p)
        return nullptr;
    for (size_t i = 0; i <= n; ++i)
        p[i] = (wchar_t)(unsigned char)s[i];
    return p;
}

static void free_wlist(PyWideStringList *list) {
    if (!list)
        return;
    if (list->items) {
        for (Py_ssize_t i = 0; i < list->length; ++i)
            free(list->items[i]);
        free(list->items);
        list->items = nullptr;
    }
    list->length = 0;
}

} // namespace capi

extern "C" {

PyStatus PyStatus_Ok(void) {
    PyStatus s{};
    s._type = 0;
    return s;
}
PyStatus PyStatus_Error(const char *err_msg) {
    PyStatus s{};
    s._type = 1;
    s.err_msg = err_msg ? err_msg : "error";
    return s;
}
PyStatus PyStatus_NoMemory(void) { return PyStatus_Error("memory allocation failed"); }
PyStatus PyStatus_Exit(int exitcode) {
    PyStatus s{};
    s._type = 2;
    s.exitcode = exitcode;
    return s;
}
int PyStatus_Exception(PyStatus err) { return err._type != 0 ? 1 : 0; }
int PyStatus_IsError(PyStatus err) { return err._type == 1 ? 1 : 0; }
int PyStatus_IsExit(PyStatus err) { return err._type == 2 ? 1 : 0; }

PyStatus PyWideStringList_Append(PyWideStringList *list, const wchar_t *item) {
    if (!list || !item)
        return PyStatus_Error("invalid PyWideStringList_Append arguments");
    return PyWideStringList_Insert(list, list->length, item);
}

PyStatus PyWideStringList_Insert(PyWideStringList *list, Py_ssize_t index, const wchar_t *item) {
    if (!list || !item)
        return PyStatus_Error("invalid PyWideStringList_Insert arguments");
    if (index < 0)
        index = 0;
    if (index > list->length)
        index = list->length;
    wchar_t *copy = capi::dup_wstr(item);
    if (!copy)
        return PyStatus_NoMemory();
    auto **ni = (wchar_t **)realloc(list->items, (size_t)(list->length + 1) * sizeof(wchar_t *));
    if (!ni) {
        free(copy);
        return PyStatus_NoMemory();
    }
    list->items = ni;
    if (index < list->length)
        memmove(&list->items[index + 1], &list->items[index],
                (size_t)(list->length - index) * sizeof(wchar_t *));
    list->items[index] = copy;
    list->length++;
    return PyStatus_Ok();
}

void PyPreConfig_InitPythonConfig(PyPreConfig *config) {
    if (!config)
        return;
    memset(config, 0, sizeof(*config));
    config->_config_init = 1;
    config->parse_argv = 1;
    config->use_environment = 1;
    config->configure_locale = 1;
    config->utf8_mode = 1;
}

void PyPreConfig_InitIsolatedConfig(PyPreConfig *config) {
    if (!config)
        return;
    memset(config, 0, sizeof(*config));
    config->_config_init = 2;
    config->isolated = 1;
    config->utf8_mode = 1;
}

PyStatus Py_PreInitialize(const PyPreConfig *src_config) {
    (void)src_config;
    capi::capi_static_init();
    return PyStatus_Ok();
}

PyStatus Py_PreInitializeFromBytesArgs(const PyPreConfig *src_config, Py_ssize_t argc, char **argv) {
    (void)src_config;
    capi::capi_static_init();
    if (argc > 0 && argv) {
        capi::g.argv_store.clear();
        for (Py_ssize_t i = 0; i < argc; ++i) {
            if (argv[i]) {
                wchar_t *w = capi::utf8_to_wstr(argv[i]);
                capi::g.argv_store.push_back(w ? w : L"");
                free(w);
            } else {
                capi::g.argv_store.push_back(L"");
            }
        }
    }
    return PyStatus_Ok();
}

PyStatus Py_PreInitializeFromArgs(const PyPreConfig *src_config, Py_ssize_t argc, wchar_t **argv) {
    (void)src_config;
    capi::capi_static_init();
    if (argc > 0 && argv) {
        capi::g.argv_store.clear();
        for (Py_ssize_t i = 0; i < argc; ++i)
            capi::g.argv_store.push_back(argv[i] ? argv[i] : L"");
    }
    return PyStatus_Ok();
}

void PyConfig_InitPythonConfig(PyConfig *config) {
    if (!config)
        return;
    memset(config, 0, sizeof(*config));
    config->_config_init = 1;
    config->use_environment = 1;
    config->install_signal_handlers = 1;
    config->parse_argv = 1;
    std::lock_guard<std::mutex> lk(capi::g_cfg_mu);
    capi::g_cfg_states[config] = capi::CfgState{false, true, {}, {}, {}, {}};
}

void PyConfig_InitIsolatedConfig(PyConfig *config) {
    if (!config)
        return;
    memset(config, 0, sizeof(*config));
    config->_config_init = 2;
    config->isolated = 1;
    std::lock_guard<std::mutex> lk(capi::g_cfg_mu);
    capi::g_cfg_states[config] = capi::CfgState{true, false, {}, {}, {}, {}};
}

void PyConfig_Clear(PyConfig *config) {
    if (!config)
        return;
    capi::free_wlist(&config->orig_argv);
    capi::free_wlist(&config->argv);
    if (config->filesystem_encoding) {
        free(config->filesystem_encoding);
        config->filesystem_encoding = nullptr;
    }
    if (config->filesystem_errors) {
        free(config->filesystem_errors);
        config->filesystem_errors = nullptr;
    }
    if (config->pycache_prefix) {
        free(config->pycache_prefix);
        config->pycache_prefix = nullptr;
    }
    std::lock_guard<std::mutex> lk(capi::g_cfg_mu);
    auto it = capi::g_cfg_states.find(config);
    if (it != capi::g_cfg_states.end()) {
        for (wchar_t *p : it->second.owned_strs)
            free(p);
        capi::g_cfg_states.erase(it);
    }
}

PyStatus PyConfig_SetString(PyConfig *config, wchar_t **config_str, const wchar_t *str) {
    if (!config || !config_str)
        return PyStatus_Error("invalid PyConfig_SetString arguments");
    wchar_t *copy = str ? capi::dup_wstr(str) : nullptr;
    if (str && !copy)
        return PyStatus_NoMemory();
    {
        std::lock_guard<std::mutex> lk(capi::g_cfg_mu);
        auto &st = capi::g_cfg_states[config];
        if (*config_str) {
            for (auto it = st.owned_strs.begin(); it != st.owned_strs.end(); ++it) {
                if (*it == *config_str) {
                    free(*it);
                    st.owned_strs.erase(it);
                    break;
                }
            }
        }
        *config_str = copy;
        if (copy)
            st.owned_strs.push_back(copy);
    }
    return PyStatus_Ok();
}

PyStatus PyConfig_SetBytesString(PyConfig *config, wchar_t **config_str, const char *str) {
    if (!config || !config_str)
        return PyStatus_Error("invalid PyConfig_SetBytesString arguments");
    wchar_t *w = str ? capi::utf8_to_wstr(str) : nullptr;
    if (str && !w)
        return PyStatus_NoMemory();
    PyStatus r = PyConfig_SetString(config, config_str, w);
    free(w);
    return r;
}

PyStatus PyConfig_SetArgv(PyConfig *config, Py_ssize_t argc, wchar_t *const *argv) {
    if (!config)
        return PyStatus_Error("NULL PyConfig");
    capi::free_wlist(&config->argv);
    std::vector<std::wstring> vec;
    for (Py_ssize_t i = 0; i < argc; ++i) {
        const wchar_t *s = (argv && argv[i]) ? argv[i] : L"";
        PyStatus st = PyWideStringList_Append(&config->argv, s);
        if (PyStatus_Exception(st))
            return st;
        vec.emplace_back(s);
    }
    std::lock_guard<std::mutex> lk(capi::g_cfg_mu);
    capi::g_cfg_states[config].argv = std::move(vec);
    return PyStatus_Ok();
}

PyStatus PyConfig_SetBytesArgv(PyConfig *config, Py_ssize_t argc, char *const *argv) {
    if (!config)
        return PyStatus_Error("NULL PyConfig");
    capi::free_wlist(&config->argv);
    std::vector<std::wstring> vec;
    for (Py_ssize_t i = 0; i < argc; ++i) {
        wchar_t *w = (argv && argv[i]) ? capi::utf8_to_wstr(argv[i]) : capi::dup_wstr(L"");
        if (!w)
            return PyStatus_NoMemory();
        PyStatus st = PyWideStringList_Append(&config->argv, w);
        vec.emplace_back(w);
        free(w);
        if (PyStatus_Exception(st))
            return st;
    }
    std::lock_guard<std::mutex> lk(capi::g_cfg_mu);
    capi::g_cfg_states[config].argv = std::move(vec);
    return PyStatus_Ok();
}

PyStatus PyConfig_SetWideStringList(PyConfig *config, PyWideStringList *list, Py_ssize_t length, wchar_t **items) {
    (void)config;
    if (!list)
        return PyStatus_Error("NULL PyWideStringList");
    capi::free_wlist(list);
    for (Py_ssize_t i = 0; i < length; ++i) {
        PyStatus st = PyWideStringList_Append(list, (items && items[i]) ? items[i] : L"");
        if (PyStatus_Exception(st))
            return st;
    }
    return PyStatus_Ok();
}

PyStatus PyConfig_Read(PyConfig *config) {
    if (!config)
        return PyStatus_Error("NULL PyConfig");
    return PyStatus_Ok();
}

PyStatus Py_InitializeFromConfig(const PyConfig *config) {
    if (config) {
        std::vector<std::wstring> argv_copy;
        {
            std::lock_guard<std::mutex> lk(capi::g_cfg_mu);
            auto it = capi::g_cfg_states.find(config);
            if (it != capi::g_cfg_states.end())
                argv_copy = it->second.argv;
        }
        if (argv_copy.empty() && config->argv.length > 0 && config->argv.items) {
            for (Py_ssize_t i = 0; i < config->argv.length; ++i)
                argv_copy.emplace_back(config->argv.items[i] ? config->argv.items[i] : L"");
        }
        if (!argv_copy.empty())
            capi::g.argv_store = std::move(argv_copy);
    }
    Py_InitializeEx(config ? config->install_signal_handlers : 1);
    if (!Py_IsInitialized())
        return PyStatus_Error("Py_InitializeEx failed");
    return PyStatus_Ok();
}

void Py_ExitStatusException(PyStatus err) {
    if (PyStatus_IsExit(err))
        exit(err.exitcode);
    Py_FatalError(err.err_msg ? err.err_msg : "Python initialization error");
}

} // extern "C"
