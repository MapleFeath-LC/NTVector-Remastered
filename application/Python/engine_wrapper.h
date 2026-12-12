#pragma once
#include <Python.h>
#include <string>
#include <vector>
#include <initializer_list>
#include <array>
#include <functional>
#include "Logger.h"
#include "CommandOutput.h"
#include "PlayerList.h"
#include "Respawn.h"
#include "Py3Compat.h"

extern "C" {
    void trigger_event(const char* event_name, PyObject* args_array);
    void trigger_event_with_args(const char* event_name, int arg_count, ...);
    // 「该事件是否有监听者」。定义在 engine.cpp，内部复用 has_handlers_for 的
    // thread_local 存在性缓存。⚠ 只能在**已持 GIL** 时调用（见表内说明）。
    bool engine_has_handlers(const char* event_name);
    // ★ 无 GIL 快路径：在取 GIL **之前**判断「本事件确定无监听者」。
    // 仅当 thread_local 缓存的结论仍有效（表版本未变）且为否定时返回 true ⇒
    // 可安全跳过本次派发（连 PyGILState_Ensure 都不取）。语义见 engine.cpp 定义处。
    bool engine_no_handlers_fast(const char* event_name);
    bool engine_submit_event_task(std::function<void()> fn);
}

class PythonEventEngine {
private:

public:
    // 构造函数
    PythonEventEngine() {
    }

    void triggerEvent(const std::string& event_name) {
        LOG(LOG_VERBOSE, "[Engine] Event Trigger: ", event_name);
        if (engine_no_handlers_fast(event_name.c_str())) return;   // ★ 无 GIL 快路径
        PyGILState_STATE gstate = PyGILState_Ensure();
        if (!hasHandlers(event_name)) {          // 无监听者：连空列表都不必建
            PyGILState_Release(gstate);
            return;
        }

        PyObject* empty_list = PyList_New(0);
        // PyList_New 内存不足时返回 NULL；随后 Py_DECREF(NULL) 会崩进程，
        // 且 trigger_event 的 `!args_array` 前置守卫会把 NULL 静默丢掉（事件不发）。
        if (empty_list == NULL) {
            PyErr_NoMemory();
            PyGILState_Release(gstate);
            return;
        }
        trigger_event(event_name.c_str(), empty_list);
        Py_DECREF(empty_list);

        PyGILState_Release(gstate);
    }

    // 触发带 Python 对象参数的 Python 侧事件
    // 注意：args_array 是**借用**语义（trigger_event 内部不窃取、不归还引用），
    void triggerEvent(const std::string& event_name, PyObject* args_array) {
        LOG(LOG_VERBOSE, "[Engine] Event Trigger: ", event_name);
        if (args_array == NULL) {
            // trigger_event 内部会把 NULL 当作"无参数"直接返回，事件被静默丢弃。
            // 这里补一条告警，避免"事件发了但插件没收到"变成无声故障。
            if (Params::logger && Logger::getInstance().isEnabled(LOG_WARN))
                Logger::getInstance().log(LOG_WARN,
                    std::string() + "[Engine] triggerEvent('" + event_name +
                    "') called with NULL args_array; event dropped");
            return;
        }
        // 无监听者时连 GIL 都不取：与其余 trigger* 重载同款快路径。
        // 本重载对 args_array 只借用、不增删引用，提前返回不改变调用方持有的引用。
        if (engine_no_handlers_fast(event_name.c_str())) return;
        PyGILState_STATE gstate = PyGILState_Ensure();
        trigger_event(event_name.c_str(), args_array);
        PyGILState_Release(gstate);
    }

    // 触发带参数向量的 Python 侧事件
    void triggerEvent(const std::string& event_name, const std::vector<PyObject*>& args) {
        LOG(LOG_VERBOSE, "[Engine] Event Trigger: ", event_name);
        if (engine_no_handlers_fast(event_name.c_str())) return;   // ★ 无 GIL 快路径
        PyGILState_STATE gstate = PyGILState_Ensure();
        if (!hasHandlers(event_name)) {
            PyGILState_Release(gstate);
            return;
        }

        PyObject* args_list = PyList_New(args.size());
        if (!args_list) {
            PyErr_Print();
            Logger::getInstance().log(LOG_ERROR, "[Engine] Failed to create Python args list");
            PyGILState_Release(gstate);
            return;
        }
        for (size_t i = 0; i < args.size(); i++) {
            // Py_INCREF(NULL) 会崩；且不能简单跳过（槽位留空会让
            // PyList_GetItem 返回 NULL）——统一交给 helper 处理。
            setIncrefListItem(args_list, (Py_ssize_t)i, args[i]);
        }

        trigger_event(event_name.c_str(), args_list);
        Py_DECREF(args_list);

        PyGILState_Release(gstate);
    }

    // 触发初始化列表参数的 Python 侧事件
    void triggerEvent(const std::string& event_name, std::initializer_list<PyObject*> args) {
        LOG(LOG_VERBOSE, "[Engine] Event Trigger: ", event_name);
        if (engine_no_handlers_fast(event_name.c_str())) return;   // ★ 无 GIL 快路径
        PyGILState_STATE gstate = PyGILState_Ensure();
        if (!hasHandlers(event_name)) {
            PyGILState_Release(gstate);
            return;
        }

        PyObject* args_list = PyList_New(args.size());
        if (!args_list) {
            PyErr_Print();
            Logger::getInstance().log(LOG_ERROR, "[Engine] Failed to create Python args list");
            PyGILState_Release(gstate);
            return;
        }
        size_t i = 0;
        for (auto arg : args) {
            // arg 为 NULL 时不能直接 continue：槽位留空会让 PyList_GetItem
            // 返回 NULL 且不设异常，调用方拿到 NULL 后崩。
            // 统一交给 setIncrefListItem 处理（NULL 则填 None 占位）。
            setIncrefListItem(args_list, i++, arg);
        }

        trigger_event(event_name.c_str(), args_list);
        Py_DECREF(args_list);

       PyGILState_Release(gstate);
    }

    // 模板函数：自动把 C++ 参数转成 Python 对象
    template<typename... Args>
    void trigger(const std::string& event_name, Args&&... args) {
        LOG(LOG_VERBOSE, "[Engine] Event Trigger: ", event_name);
        // 收包线程上最密集的一处：无监听者时连 GIL 都不取（快路径），
        // 退一步也省掉 PyList_New + 每个实参一次 PyObject 分配。
        if (engine_no_handlers_fast(event_name.c_str())) return;   // ★ 无 GIL 快路径
        PyGILState_STATE gstate = PyGILState_Ensure();
        if (!hasHandlers(event_name)) {
            PyGILState_Release(gstate);
            return;
        }

        PyObject* args_list = PyList_New(sizeof...(Args));
        if (!args_list) {
            PyErr_Print();
            Logger::getInstance().log(LOG_ERROR, "[Engine] Failed to create Python args list");
            PyGILState_Release(gstate);
            return;
        }

        addArgumentsToList(args_list, 0, std::forward<Args>(args)...);

        trigger_event(event_name.c_str(), args_list);
        Py_DECREF(args_list);

        PyGILState_Release(gstate);
    }

    // 异步派发：实参按值拷进任务，接收线程零 GIL；池满退回同步。
    template<typename... Args>
    void triggerAsync(const std::string& event_name, Args... args) {
        if (engine_no_handlers_fast(event_name.c_str())) return;
        std::function<void()> task = [event_name, args...]() mutable {
            PythonEventEngine e;
            e.trigger(event_name, args...);
        };
        if (engine_submit_event_task(task)) return;
        task();
    }

    // 任意构造 PyObject 的事件：builder 在池线程持 GIL 执行；池满退回同步。
    template<typename Fn>
    void runOnEventPoolAsync(Fn fn) {
        std::function<void()> task(std::move(fn));
        if (engine_submit_event_task(task)) return;
        task();
    }
    // 二进制载荷异步派发：payload 按值拷入任务
    void triggerBytesAsync(const std::string& event_name, const std::string& binary) {
        if (engine_no_handlers_fast(event_name.c_str())) return;
        std::function<void()> task = [event_name, binary]() mutable {
            PythonEventEngine e;
            e.triggerBytes(event_name, binary);
        };
        if (engine_submit_event_task(task)) return;
        task();
    }


    void trigger(const std::string& event_name, PyObject* args) {
        if (args == NULL) {
            if (Params::logger && Logger::getInstance().isEnabled(LOG_WARN))
                Logger::getInstance().log(LOG_WARN,
                    std::string() + "[Engine] trigger('" + event_name +
                    "') called with NULL args; event dropped");
            return;
        }
        // 无监听者时连 GIL 都不取：与其它 trigger* 重载一致（args 为借用，不影响引用计数）。
        if (engine_no_handlers_fast(event_name.c_str())) return;
        // 与其它 trigger* 重载一致：先取 GIL 再做任何 PyObject 操作
        //（PyGILState_Ensure 对已持 GIL 的线程可安全重入）。
        PyGILState_STATE gstate = PyGILState_Ensure();
        trigger_event(event_name.c_str(), args);
        PyGILState_Release(gstate);
    }

    // 触发 payload 为原始二进制的事件（rpc 数据、包体）。Py3 下 std::string 重载会按 UTF-8
    void triggerBytes(const std::string& event_name, const std::string& binary) {
        if (engine_no_handlers_fast(event_name.c_str())) return;   // ★ 无 GIL 快路径
        PyGILState_STATE gstate = PyGILState_Ensure();
        if (!hasHandlers(event_name)) {          // 无监听者：bytes 与列表都不必造
            PyGILState_Release(gstate);
            return;
        }
        PyObject* b = PyBytes_FromStringAndSize(binary.data(), (Py_ssize_t)binary.size());
        if (!b) {
            PyErr_Print();
            PyGILState_Release(gstate);
            return;
        }
        PyObject* args = PyList_New(1);
        if (!args) {
            PyErr_NoMemory();
            Py_DECREF(b);          // b 尚未被窃取，必须归还
            PyGILState_Release(gstate);
            return;
        }
        setListItem(args, 0, b);   // steals the reference to b
        trigger_event(event_name.c_str(), args);
        Py_DECREF(args);
        PyGILState_Release(gstate);
    }

private:
    // 递归终止重载
    void addArgumentsToList(PyObject* list, int index) {
        // 递归终止
    }

    // 递归地把参数加入列表
    template<typename T, typename... Rest>
    void addArgumentsToList(PyObject* list, int index, T&& value, Rest&&... rest) {
        PyObject* py_obj = convertToPythonObject(std::forward<T>(value));
        setListItem(list, index, py_obj);
        addArgumentsToList(list, index + 1, std::forward<Rest>(rest)...);
    }

    // ===== 整型转换：不要为 long / uint64_t / int64_t 写三个重载 =====
    PyObject* convertToPythonObject(int value) {
        return PyLong_FromLong(value);
    }

    // 32 位无符号必须显式给出：否则 uint32_t 在 int / long / double 之间产生
    // 算术提升歧义（这是原有实现就存在的问题，顺带修掉）。
    PyObject* convertToPythonObject(unsigned int value) {
        return PyLong_FromUnsignedLong(value);
    }

    template<typename T>
    typename std::enable_if<
        std::is_same<T, long long>::value ||
        std::is_same<T, unsigned long long>::value ||
        std::is_same<T, long>::value ||
        std::is_same<T, unsigned long>::value,
        PyObject*>::type
    convertToPythonObject(T value) {
        return PyLong_FromLongLong((long long)value);
    }

    PyObject* convertToPythonObject(double value) {
        return PyFloat_FromDouble(value);
    }
    PyObject* convertToPythonObject(std::vector<std::string>& value) {

        // Pre-allocate list with exact size; SetItem steals ref (no DECREF needed).
        PyObject* py_list = PyList_New(value.size());
        if (py_list == NULL) {
            PyErr_SetString(PyExc_MemoryError, "Failed to create Python list");
            return NULL;
        }

        for (size_t i = 0; i < value.size(); ++i) {
            PyObject* py_str = PyTextFromUtf8(value[i].c_str());
            if (py_str == NULL) {
                Py_DECREF(py_list);
                PyErr_SetString(PyExc_TypeError, "Failed to convert C++ string to Python str");
                return NULL;
            }
            setListItem(py_list, i, py_str);
        }

        return py_list;
    }
PyObject* convertToPythonObject(const char* value) {
        return PyTextFromUtf8(value);
    }

    PyObject* convertToPythonObject(const std::string& value) {
        return PyTextFromUtf8(value.c_str(), (Py_ssize_t)value.size());
    }

    PyObject* convertToPythonObject(const std::vector<uint8_t>& value) {
        return PyBytes_FromStringAndSize((const char*)value.data(), (Py_ssize_t)value.size());
    }

    PyObject* convertToPythonObject(bool value) {
        return PyBool_FromLong(value ? 1 : 0);
    }

    // 传入 Python 对象直接透传（INCREF 后归还）
    PyObject* convertToPythonObject(PyObject* value) {
        if (value == NULL) return NULL;   // Py_INCREF(NULL) 会崩
        Py_INCREF(value);
        return value;
    }

    // ===== CommandOutput 相关类型转换 =====

    // 将 UUID (16字节数组) 转换为 Python 字符串 (十六进制格式)
    PyObject* convertUUIDToPythonString(const std::array<uint8_t, 16>& uuid) {
        char hex_str[37]; // 32 hex chars + 4 dashes + null terminator
        snprintf(hex_str, sizeof(hex_str),
            "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
            uuid[0], uuid[1], uuid[2], uuid[3],
            uuid[4], uuid[5],
            uuid[6], uuid[7],
            uuid[8], uuid[9],
            uuid[10], uuid[11], uuid[12], uuid[13], uuid[14], uuid[15]);
        return PyTextFromUtf8(hex_str);
    }

    // ===== 类型转换辅助 =====

    // 写字段并归还引用。不能直接 PyDict_SetItemString + Py_DECREF：任何 PyXxx_FromXxx 失败都
    // 返回 NULL，Py_DECREF(NULL) 会直接崩进程。
    // v 为 NULL 时**写 None 占位**而非丢字段（丢字段会让插件侧抛 KeyError），并清异常。
    void setDictItem(PyObject* dict, const char* key, PyObject* v) {
        if (dict == NULL) {
            Py_XDECREF(v);   // 无处安放则归还，避免泄漏
            return;
        }
        if (v == NULL) {
            PyErr_Clear();
            Py_INCREF(Py_None);
            if (PyDict_SetItemString(dict, key, Py_None) < 0) {
                PyErr_Clear();
            }
            Py_DECREF(Py_None);   // PyDict_SetItemString 不窃取引用，归还上面那次 INCREF
            return;
        }
        if (PyDict_SetItemString(dict, key, v) < 0) {
            // 写失败（dict 被设了不可变/内存不足）：清异常，字段留空继续。
            PyErr_Clear();
        }
        Py_DECREF(v);   // PyDict_SetItemString 不窃取引用
    }

    // 「该事件当前有没有监听者」。⚠ 调用前必须已持有 GIL。
    bool hasHandlers(const std::string& event_name) const {
        return engine_has_handlers(event_name.c_str());
    }

    // 写列表元素并归还引用（PyList_SetItem 窃取引用）。
    // 元素构造返回 NULL 时必须**用 None 占位**：留空槽会让 PyList_GetItem 返回 NULL
    // 且不设异常，插件拿到 NULL 后通常直接崩。异常状态一并清掉。
    void setListItem(PyObject* list, Py_ssize_t index, PyObject* v) {
        if (list == NULL || index < 0 || index >= PyList_Size(list)) {
            Py_XDECREF(v);   // 无处安放，归还引用避免泄漏
            return;
        }
        if (v == NULL) {
            PyErr_Clear();
            Py_INCREF(Py_None);
            PyList_SetItem(list, index, Py_None);   // 占位，窃取这次 INCREF
            return;
        }
        PyList_SetItem(list, index, v);             // 窃取引用
    }

    // 写入一个**调用方已持有引用**的元素：成功时对 v INCREF 一次再安放（调用方原引用
    // 不变）；v 为 NULL 时填 None 占位 —— 既避免 PyList_GetItem 返回 NULL，也避免
    // Py_INCREF(NULL) 直接崩进程。
    void setIncrefListItem(PyObject* list, Py_ssize_t index, PyObject* v) {
        if (list == NULL || index < 0 || index >= PyList_Size(list)) {
            return;   // 列表不可用：不持有任何引用需归还（借用的 v 不动）
        }
        if (v == NULL) {
            Py_INCREF(Py_None);
            PyList_SetItem(list, index, Py_None);
            return;
        }
        Py_INCREF(v);
        PyList_SetItem(list, index, v);   // 窃取这次 INCREF
    }

    // 将 CommandOrigin 转换为 Python 字典
    PyObject* convertToPythonObject(const CommandOrigin& origin) {
        PyObject* dict = PyDict_New();
        if (dict == NULL) {
            PyErr_SetString(PyExc_MemoryError, "Failed to create Python dict for CommandOrigin");
            return NULL;
        }

        // Origin 类型
        PyObject* py_origin = PyLong_FromLong(origin.Origin);
        setDictItem(dict, "origin", py_origin);

        // UUID
        PyObject* py_uuid = convertUUIDToPythonString(origin.UUID);
        setDictItem(dict, "uuid", py_uuid);

        // RequestID
        PyObject* py_request_id = PyTextFromUtf8(origin.RequestID.c_str());
        setDictItem(dict, "request_id", py_request_id);

        // PlayerUniqueID
        PyObject* py_player_id = PyLong_FromLongLong(origin.PlayerUniqueID);
        setDictItem(dict, "player_unique_id", py_player_id);

        return dict;
    }

    // 将 CommandOutputMessage 转换为 Python 字典
    PyObject* convertToPythonObject(const CommandOutputMessage& msg) {
        PyObject* dict = PyDict_New();
        if (dict == NULL) {
            PyErr_SetString(PyExc_MemoryError, "Failed to create Python dict for CommandOutputMessage");
            return NULL;
        }

        // Success
        PyObject* py_success = PyBool_FromLong(msg.Success ? 1 : 0);
        setDictItem(dict, "success", py_success);

        // Message
        PyObject* py_message = PyTextFromUtf8(msg.Message.c_str());
        setDictItem(dict, "message", py_message);

        // Parameters (字符串列表)
        PyObject* py_params = PyList_New(msg.Parameters.size());
        if (py_params == NULL) {
            PyErr_NoMemory();   // 字段留空，异常交给上层
        }
        else {
            for (size_t i = 0; i < msg.Parameters.size(); i++) {
                PyObject* py_param = PyTextFromUtf8(msg.Parameters[i].c_str());
                setListItem(py_params, i, py_param);   // SetItem steals reference
            }
            setDictItem(dict, "parameters", py_params);
        }

        return dict;
    }

    // 将 std::vector<CommandOutputMessage> 转换为 Python 列表
    PyObject* convertToPythonObject(const std::vector<CommandOutputMessage>& messages) {
        PyObject* py_list = PyList_New(messages.size());
        if (py_list == NULL) {
            PyErr_SetString(PyExc_MemoryError, "Failed to create Python list for CommandOutputMessages");
            return NULL;
        }

        for (size_t i = 0; i < messages.size(); i++) {
            PyObject* py_msg = convertToPythonObject(messages[i]);
            setListItem(py_list, i, py_msg);   // SetItem steals reference
        }

        return py_list;
    }

    // 将 CommandOutput 转换为 Python 字典
    PyObject* convertToPythonObject(const CommandOutput& output) {
        PyObject* dict = PyDict_New();
        if (dict == NULL) {
            PyErr_SetString(PyExc_MemoryError, "Failed to create Python dict for CommandOutput");
            return NULL;
        }

        // Origin (命令来源)
        PyObject* py_origin = convertToPythonObject(output.Origin);
        setDictItem(dict, "origin", py_origin);

        // OutputType
        PyObject* py_output_type = PyLong_FromLong(output.OutputType);
        setDictItem(dict, "output_type", py_output_type);

        // SuccessCount
        PyObject* py_success_count = PyLong_FromLong(output.SuccessCount);
        setDictItem(dict, "success_count", py_success_count);

        // OutputMessages
        PyObject* py_messages = convertToPythonObject(output.OutputMessages);
        setDictItem(dict, "output_messages", py_messages);

        // DataSet (仅当 OutputType == 4 时有值)
        PyObject* py_dataset = PyTextFromUtf8(output.DataSet.c_str());
        setDictItem(dict, "data_set", py_dataset);

        return dict;
    }

    // ===== PlayerList 相关类型转换 =====

    // 将标准布局的 PlayerSkinImage 转成 {width, height, data}（data 为 bytes）。
    PyObject* convertPlayerSkinImage(const PlayerSkinImage& image) {
        PyObject* dict = PyDict_New();
        if (dict == NULL) {
            PyErr_SetString(PyExc_MemoryError, "Failed to create Python dict for PlayerSkinImage");
            return NULL;
        }
        setDictItem(dict, "width", PyLong_FromLong(image.Width));
        setDictItem(dict, "height", PyLong_FromLong(image.Height));
        setDictItem(dict, "data", convertToPythonObject(image.Data));
        return dict;
    }

    // 将 PlayerSkin 转换为 Python 字典 (简化版，包含主要字段)
    PyObject* convertToPythonObject(const PlayerSkin& skin) {
        PyObject* dict = PyDict_New();
        if (dict == NULL) {
            PyErr_SetString(PyExc_MemoryError, "Failed to create Python dict for PlayerSkin");
            return NULL;
        }

        // SkinID
        PyObject* py_skin_id = PyTextFromUtf8(skin.SkinID.c_str());
        setDictItem(dict, "skin_id", py_skin_id);

        // PlayFabID
        PyObject* py_playfab_id = PyTextFromUtf8(skin.PlayFabID.c_str());
        setDictItem(dict, "playfab_id", py_playfab_id);

        // 皮肤图像尺寸
        PyObject* py_skin_width = PyLong_FromLong(skin.SkinImageWidth);
        setDictItem(dict, "skin_image_width", py_skin_width);

        PyObject* py_skin_height = PyLong_FromLong(skin.SkinImageHeight);
        setDictItem(dict, "skin_image_height", py_skin_height);

        // 披风图像尺寸
        PyObject* py_cape_width = PyLong_FromLong(skin.CapeImageWidth);
        setDictItem(dict, "cape_image_width", py_cape_width);

        PyObject* py_cape_height = PyLong_FromLong(skin.CapeImageHeight);
        setDictItem(dict, "cape_image_height", py_cape_height);

        // CapeID
        PyObject* py_cape_id = PyTextFromUtf8(skin.CapeID.c_str());
        setDictItem(dict, "cape_id", py_cape_id);

        // FullID
        PyObject* py_full_id = PyTextFromUtf8(skin.FullID.c_str());
        setDictItem(dict, "full_id", py_full_id);

        // ArmSize
        PyObject* py_arm_size = PyTextFromUtf8(skin.ArmSize.c_str());
        setDictItem(dict, "arm_size", py_arm_size);

        // SkinColour
        PyObject* py_skin_colour = PyTextFromUtf8(skin.SkinColour.c_str());
        setDictItem(dict, "skin_colour", py_skin_colour);

        // 布尔标志
        PyObject* py_premium = PyBool_FromLong(skin.PremiumSkin ? 1 : 0);
        setDictItem(dict, "premium_skin", py_premium);

        PyObject* py_persona = PyBool_FromLong(skin.PersonaSkin ? 1 : 0);
        setDictItem(dict, "persona_skin", py_persona);

        PyObject* py_trusted = PyBool_FromLong(skin.Trusted ? 1 : 0);
        setDictItem(dict, "trusted", py_trusted);

        // 动画数量 (网易版直接存储数量)
        PyObject* py_anim_count = PyLong_FromLong(skin.AnimationCount);
        setDictItem(dict, "animation_count", py_anim_count);

        // SkinResourcePatch
        PyObject* py_resource_patch = PyTextFromUtf8(skin.SkinResourcePatch.c_str());
        setDictItem(dict, "skin_resource_patch", py_resource_patch);

        // ===== 标准布局（1.21.120）新增字段 =====
        // 上面的 skin_image_width/height 等是兼容视图；这里按标准布局给出
        // 完整结构（宽度/高度/数据成对出现，避免调用方自己去拼）。

        // 皮肤图像
        setDictItem(dict, "skin_image", convertPlayerSkinImage(skin.SkinImage));

        // 动画列表：[{skin_image, animation_type, animation_frames, expression_type}]
        PyObject* py_animations = PyList_New(skin.Animations.size());
        if (py_animations == NULL) {
            PyErr_NoMemory();
        }
        else {
            for (size_t i = 0; i < skin.Animations.size(); i++) {
                const PlayerSkinAnimation& animation = skin.Animations[i];
                PyObject* animation_dict = PyDict_New();
                if (animation_dict == NULL) {
                    // 单项构造失败：填 None 占位，不整体失败（与其它转换层一致）
                    setListItem(py_animations, (Py_ssize_t)i, NULL);
                    continue;
                }
                setDictItem(animation_dict, "skin_image", convertPlayerSkinImage(animation.SkinImage));
                setDictItem(animation_dict, "animation_type", PyLong_FromLong(animation.AnimationType));
                setDictItem(animation_dict, "animation_frames", PyFloat_FromDouble((double)animation.AnimationFrames));
                setDictItem(animation_dict, "expression_type", PyFloat_FromDouble((double)animation.ExpressionType));
                setListItem(py_animations, (Py_ssize_t)i, animation_dict);
            }
            setDictItem(dict, "animations", py_animations);
        }

        // 披风图像
        setDictItem(dict, "cape_image", convertPlayerSkinImage(skin.CapeImage));

        // 几何 / 动画数据
        setDictItem(dict, "geometry_data", PyTextFromUtf8(skin.GeometryData));
        setDictItem(dict, "geometry_data_version", PyTextFromUtf8(skin.GeometryDataVersion));
        setDictItem(dict, "animation_data", PyTextFromUtf8(skin.AnimationData));

        // Persona 部件记录：[{piece_id, piece_type, pack_id, is_default_piece, product_id}]
        PyObject* py_piece_records = PyList_New(skin.PersonaPieceRecords.size());
        if (py_piece_records == NULL) {
            PyErr_NoMemory();
        }
        else {
            for (size_t i = 0; i < skin.PersonaPieceRecords.size(); i++) {
                const PlayerPersonaPiece& piece = skin.PersonaPieceRecords[i];
                PyObject* piece_dict = PyDict_New();
                if (piece_dict == NULL) {
                    setListItem(py_piece_records, (Py_ssize_t)i, NULL);
                    continue;
                }
                setDictItem(piece_dict, "piece_id", PyTextFromUtf8(piece.PieceID));
                setDictItem(piece_dict, "piece_type", PyTextFromUtf8(piece.PieceType));
                setDictItem(piece_dict, "pack_id", PyTextFromUtf8(piece.PackID));
                setDictItem(piece_dict, "is_default_piece", PyBool_FromLong(piece.IsDefaultPiece ? 1 : 0));
                setDictItem(piece_dict, "product_id", PyTextFromUtf8(piece.ProductID));
                setListItem(py_piece_records, (Py_ssize_t)i, piece_dict);
            }
            setDictItem(dict, "persona_piece_records", py_piece_records);
        }

        // Persona 染色记录：[{piece_type, colors: [str, ...]}]
        PyObject* py_tint_records = PyList_New(skin.PieceTintColorRecords.size());
        if (py_tint_records == NULL) {
            PyErr_NoMemory();
        }
        else {
            for (size_t i = 0; i < skin.PieceTintColorRecords.size(); i++) {
                const PlayerPieceTintColors& group = skin.PieceTintColorRecords[i];
                PyObject* group_dict = PyDict_New();
                if (group_dict == NULL) {
                    setListItem(py_tint_records, (Py_ssize_t)i, NULL);
                    continue;
                }
                setDictItem(group_dict, "piece_type", PyTextFromUtf8(group.PieceType));
                PyObject* colors = PyList_New(group.Colors.size());
                if (colors == NULL) {
                    PyErr_NoMemory();
                    setDictItem(group_dict, "colors", NULL);   // 写 None 占位
                }
                else {
                    for (size_t j = 0; j < group.Colors.size(); j++) {
                        setListItem(colors, (Py_ssize_t)j, PyTextFromUtf8(group.Colors[j]));
                    }
                    setDictItem(group_dict, "colors", colors);
                }
                setListItem(py_tint_records, (Py_ssize_t)i, group_dict);
            }
            setDictItem(dict, "piece_tint_color_records", py_tint_records);
        }

        // Persona 相关布尔标志
        setDictItem(dict, "persona_cape_on_classic_skin", PyBool_FromLong(skin.PersonaCapeOnClassicSkin ? 1 : 0));
        setDictItem(dict, "primary_user", PyBool_FromLong(skin.PrimaryUser ? 1 : 0));
        setDictItem(dict, "override_appearance", PyBool_FromLong(skin.OverrideAppearance ? 1 : 0));

        // Persona 部件列表 (网易版是字符串列表)
        PyObject* py_pieces = PyList_New(skin.PersonaPieces.size());
        if (py_pieces == NULL) {
            PyErr_NoMemory();
        }
        else {
            for (size_t i = 0; i < skin.PersonaPieces.size(); i++) {
                PyObject* py_piece = PyTextFromUtf8(skin.PersonaPieces[i].c_str());
                setListItem(py_pieces, i, py_piece);
            }
            setDictItem(dict, "persona_pieces", py_pieces);
        }

        // Persona 颜色列表
        PyObject* py_tints = PyList_New(skin.PieceTintColours.size());
        if (py_tints == NULL) {
            PyErr_NoMemory();
        }
        else {
            for (size_t i = 0; i < skin.PieceTintColours.size(); i++) {
                PyObject* py_tint = PyTextFromUtf8(skin.PieceTintColours[i].c_str());
                setListItem(py_tints, i, py_tint);
            }
            setDictItem(dict, "piece_tint_colours", py_tints);
        }

        return dict;
    }

    // 将 PlayerListEntry 转换为 Python 字典
    PyObject* convertToPythonObject(const PlayerListEntry& entry) {
        PyObject* dict = PyDict_New();
        if (dict == NULL) {
            PyErr_SetString(PyExc_MemoryError, "Failed to create Python dict for PlayerListEntry");
            return NULL;
        }

        // UUID
        PyObject* py_uuid = convertUUIDToPythonString(entry.UUID);
        setDictItem(dict, "uuid", py_uuid);

        // EntityUniqueID
        PyObject* py_entity_id = PyLong_FromLongLong(entry.EntityUniqueID);
        setDictItem(dict, "entity_unique_id", py_entity_id);

        // 旧字段名保留兼容，但值改为 **已按标准布局解码** 的 EntityUniqueID。
        // PlayerList.h 现在按 1.21.120 标准布局读（EntityUniqueID = zigzag64 解码后的值），
        // 再做一次 `~x >> 1` 是二次解码，会得到错误结果。
        PyObject* py_entity_id_ = PyLong_FromLongLong(entry.EntityUniqueID);
        setDictItem(dict, "entity_unique_id_netease", py_entity_id_);

        // Username
        PyObject* py_username = PyTextFromUtf8(entry.Username.c_str());
        setDictItem(dict, "username", py_username);

        // XUID
        PyObject* py_xuid = PyTextFromUtf8(entry.XUID.c_str());
        setDictItem(dict, "xuid", py_xuid);

        // PlatformChatID
        PyObject* py_platform_chat_id = PyTextFromUtf8(entry.PlatformChatID.c_str());
        setDictItem(dict, "platform_chat_id", py_platform_chat_id);

        // BuildPlatform
        PyObject* py_build_platform = PyLong_FromLong(entry.BuildPlatform);
        setDictItem(dict, "build_platform", py_build_platform);

        // Skin
        PyObject* py_skin = convertToPythonObject(entry.Skin);
        setDictItem(dict, "skin", py_skin);

        // Teacher
        PyObject* py_teacher = PyBool_FromLong(entry.Teacher ? 1 : 0);
        setDictItem(dict, "teacher", py_teacher);

        // Host
        PyObject* py_host = PyBool_FromLong(entry.Host ? 1 : 0);
        setDictItem(dict, "host", py_host);

        // SubClient (网易特有)
        PyObject* py_sub_client = PyBool_FromLong(entry.SubClient ? 1 : 0);
        setDictItem(dict, "sub_client", py_sub_client);

        // Unknown (网易特有)
        PyObject* py_unknown = PyLong_FromLong(entry.Unknown);
        setDictItem(dict, "unknown", py_unknown);

        // PlayerColor（标准布局里 Entries 末尾的 int32）
        PyObject* py_player_color = PyLong_FromLong(entry.PlayerColor);
        setDictItem(dict, "player_color", py_player_color);

        return dict;
    }

    // 将 std::vector<PlayerListEntry> 转换为 Python 列表
    PyObject* convertToPythonObject(const std::vector<PlayerListEntry>& entries) {
        PyObject* py_list = PyList_New(entries.size());
        if (py_list == NULL) {
            PyErr_SetString(PyExc_MemoryError, "Failed to create Python list for PlayerListEntries");
            return NULL;
        }

        for (size_t i = 0; i < entries.size(); i++) {
            PyObject* py_entry = convertToPythonObject(entries[i]);
            setListItem(py_list, i, py_entry);
        }

        return py_list;
    }

    // 将 PlayerList 转换为 Python 字典
    PyObject* convertToPythonObject(const PlayerList& playerList) {
        PyObject* dict = PyDict_New();
        if (dict == NULL) {
            PyErr_SetString(PyExc_MemoryError, "Failed to create Python dict for PlayerList");
            return NULL;
        }

        // ActionType
        PyObject* py_action_type = PyLong_FromLong(playerList.ActionType);
        setDictItem(dict, "action_type", py_action_type);

        // ActionType 字符串表示
        const char* action_str = (playerList.ActionType == PlayerListActionAdd) ? "add" : "remove";
        PyObject* py_action_str = PyTextFromUtf8(action_str);
        setDictItem(dict, "action", py_action_str);

        // 新版新增的字段名（与 "action" 同值，供按新名取值的调用点使用）
        PyObject* py_action_type_name = PyTextFromUtf8(action_str);
        setDictItem(dict, "action_type_name", py_action_type_name);

        // Entries
        PyObject* py_entries = convertToPythonObject(playerList.Entries);
        setDictItem(dict, "entries", py_entries);

        // 条目数量
        PyObject* py_count = PyLong_FromLong(static_cast<long>(playerList.Entries.size()));
        setDictItem(dict, "count", py_count);

        // Verified 位（仅 Add 分支存在，与 Entries 一一对应）
        PyObject* py_verified = PyList_New(playerList.Verified.size());
        if (py_verified == NULL) {
            PyErr_NoMemory();
        }
        else {
            for (size_t i = 0; i < playerList.Verified.size(); i++) {
                setListItem(py_verified, (Py_ssize_t)i,
                    PyBool_FromLong(playerList.Verified[i] ? 1 : 0));
            }
            setDictItem(dict, "verified", py_verified);
        }

        return dict;
    }

    // ===== Respawn 相关类型转换 =====

    // 将 Vec3 转换为 Python 字典
    PyObject* convertVec3ToPythonObject(const Vec3& vec) {
        PyObject* dict = PyDict_New();
        if (dict == NULL) {
            PyErr_SetString(PyExc_MemoryError, "Failed to create Python dict for Vec3");
            return NULL;
        }

        PyObject* py_x = PyFloat_FromDouble(static_cast<double>(vec.x));
        setDictItem(dict, "x", py_x);

        PyObject* py_y = PyFloat_FromDouble(static_cast<double>(vec.y));
        setDictItem(dict, "y", py_y);

        PyObject* py_z = PyFloat_FromDouble(static_cast<double>(vec.z));
        setDictItem(dict, "z", py_z);

        return dict;
    }

    // 将 Respawn 转换为 Python 字典
    PyObject* convertToPythonObject(const Respawn& respawn) {
        PyObject* dict = PyDict_New();
        if (dict == NULL) {
            PyErr_SetString(PyExc_MemoryError, "Failed to create Python dict for Respawn");
            return NULL;
        }

        // Position (Vec3)
        PyObject* py_position = convertVec3ToPythonObject(respawn.Position);
        setDictItem(dict, "position", py_position);

        // State
        PyObject* py_state = PyLong_FromLong(respawn.State);
        setDictItem(dict, "state", py_state);

        // State 字符串表示
        PyObject* py_state_str = PyTextFromUtf8(respawn.GetStateString());
        setDictItem(dict, "state_string", py_state_str);

        // EntityRuntimeID
        PyObject* py_entity_id = PyLong_FromUnsignedLongLong(respawn.EntityRuntimeID);
        setDictItem(dict, "entity_runtime_id", py_entity_id);

        // 便捷布尔字段
        PyObject* py_searching = PyBool_FromLong(respawn.IsSearchingForSpawn() ? 1 : 0);
        setDictItem(dict, "is_searching_for_spawn", py_searching);

        PyObject* py_ready = PyBool_FromLong(respawn.IsReadyToSpawn() ? 1 : 0);
        setDictItem(dict, "is_ready_to_spawn", py_ready);

        PyObject* py_client_ready = PyBool_FromLong(respawn.IsClientReadyToSpawn() ? 1 : 0);
        setDictItem(dict, "is_client_ready_to_spawn", py_client_ready);

        return dict;
    }

public:
    // ===== CommandOutput 专用触发函数 =====

    // 触发 CommandOutput 事件，将 CommandOutput 转换为 Python 字典
    void triggerCommandOutputEvent(const std::string& event_name, const CommandOutput& output) {
        if (Params::logger && Logger::getInstance().isEnabled(LOG_INFO)) Logger::getInstance().log(LOG_INFO, std::string() + "[Engine] CommandOutput Event: " + event_name);
        // ★ 无 GIL 快路径：没有插件监听该事件时，整套 CommandOutput 字典转换
        //（含每条消息的参数列表）全部白做 —— 命令回显在实际网络里是成批到达的。
        if (engine_no_handlers_fast(event_name.c_str())) return;
        PyGILState_STATE gstate = PyGILState_Ensure();

        PyObject* py_output = convertToPythonObject(output);
        PyObject* args_list = PyList_New(1);
        if (!args_list) {
            PyErr_NoMemory();
            Py_XDECREF(py_output);   // 已构造但尚未安放，必须归还
            PyGILState_Release(gstate);
            return;
        }
        setListItem(args_list, 0, py_output);

        trigger_event(event_name.c_str(), args_list);
        Py_DECREF(args_list);

        PyGILState_Release(gstate);
    }

    // 触发 CommandOutput 事件，附带额外参数
    template<typename... Args>
    void triggerCommandOutputEvent(const std::string& event_name, const CommandOutput& output, Args&&... extra_args) {
        if (Params::logger && Logger::getInstance().isEnabled(LOG_INFO)) Logger::getInstance().log(LOG_INFO, std::string() + "[Engine] CommandOutput Event: " + event_name);
        // ★ 无 GIL 快路径：无监听者时连转换与额外参数构造都不做。
        if (engine_no_handlers_fast(event_name.c_str())) return;
        PyGILState_STATE gstate = PyGILState_Ensure();

        // 创建参数列表: [output_dict, extra_args...]
        constexpr size_t extra_count = sizeof...(Args);
        PyObject* args_list = PyList_New(1 + extra_count);
        if (!args_list) {
            PyErr_NoMemory();
            PyGILState_Release(gstate);
            return;
        }

        // 第一个参数是 CommandOutput
        PyObject* py_output = convertToPythonObject(output);
        setListItem(args_list, 0, py_output);

        // 添加额外参数
        if constexpr (extra_count > 0) {
            addArgumentsToList(args_list, 1, std::forward<Args>(extra_args)...);
        }

        trigger_event(event_name.c_str(), args_list);
        Py_DECREF(args_list);

        PyGILState_Release(gstate);
    }

    // ===== PlayerList 专用触发函数 =====

    // 触发 PlayerList 事件，将 PlayerList 转换为 Python 字典
    // 而日志行 / no-handler 快路径 / GIL 包装 / PyErr_NoMemory 处理都必须一致。
    void triggerPlayerListEvent(const std::string& event_name, const PlayerList& playerList) {
        triggerPlayerListEvent(event_name, playerList);
    }

    // 触发 PlayerList 事件，附带额外参数
    template<typename... Args>
    void triggerPlayerListEvent(const std::string& event_name, const PlayerList& playerList, Args&&... extra_args) {
        if (Params::logger && Logger::getInstance().isEnabled(LOG_INFO)) Logger::getInstance().log(LOG_INFO, std::string() + "[Engine] PlayerList Event: " + event_name);
        // ★ 无 GIL 快路径：同上，皮肤转换是整条链路里最贵的一段。
        if (engine_no_handlers_fast(event_name.c_str())) return;
        PyGILState_STATE gstate = PyGILState_Ensure();

        constexpr size_t extra_count = sizeof...(Args);
        PyObject* args_list = PyList_New(1 + extra_count);
        if (!args_list) {
            PyErr_NoMemory();
            PyGILState_Release(gstate);
            return;
        }

        PyObject* py_player_list = convertToPythonObject(playerList);
        setListItem(args_list, 0, py_player_list);

        if constexpr (extra_count > 0) {
            addArgumentsToList(args_list, 1, std::forward<Args>(extra_args)...);
        }

        trigger_event(event_name.c_str(), args_list);
        Py_DECREF(args_list);

        PyGILState_Release(gstate);
    }

    // 触发单个 PlayerListEntry 事件
    void triggerPlayerListEntryEvent(const std::string& event_name, const PlayerListEntry& entry, bool isAdd) {
        if (Params::logger && Logger::getInstance().isEnabled(LOG_INFO)) Logger::getInstance().log(LOG_INFO, std::string() + "[Engine] PlayerListEntry Event: " + event_name);
        // ★ 无 GIL 快路径：单条条目同样带整套皮肤结构，逐条事件在没有监听者时全白做。
        if (engine_no_handlers_fast(event_name.c_str())) return;
        PyGILState_STATE gstate = PyGILState_Ensure();

        PyObject* args_list = PyList_New(2);
        if (!args_list) {
            PyErr_NoMemory();
            PyGILState_Release(gstate);
            return;
        }

        PyObject* py_entry = convertToPythonObject(entry);
        setListItem(args_list, 0, py_entry);

        PyObject* py_is_add = PyBool_FromLong(isAdd ? 1 : 0);
        setListItem(args_list, 1, py_is_add);

        trigger_event(event_name.c_str(), args_list);
        Py_DECREF(args_list);

        PyGILState_Release(gstate);
    }

    // ===== Respawn 专用触发函数 =====

    // 触发 Respawn 事件，将 Respawn 转换为 Python 字典
    void triggerRespawnEvent(const std::string& event_name, const Respawn& respawn) {
        if (Params::logger && Logger::getInstance().isEnabled(LOG_INFO)) Logger::getInstance().log(LOG_INFO, std::string() + "[Engine] Respawn Event: " + event_name);
        if (engine_no_handlers_fast(event_name.c_str())) return;   // ★ 无 GIL 快路径
        PyGILState_STATE gstate = PyGILState_Ensure();

        PyObject* py_respawn = convertToPythonObject(respawn);
        PyObject* args_list = PyList_New(1);
        if (!args_list) {
            PyErr_NoMemory();
            Py_XDECREF(py_respawn);   // 已构造但尚未安放，必须归还
            PyGILState_Release(gstate);
            return;
        }
        setListItem(args_list, 0, py_respawn);

        trigger_event(event_name.c_str(), args_list);
        Py_DECREF(args_list);

        PyGILState_Release(gstate);
    }

    // 触发 Respawn 事件，附带额外参数
    template<typename... Args>
    void triggerRespawnEvent(const std::string& event_name, const Respawn& respawn, Args&&... extra_args) {
        if (Params::logger && Logger::getInstance().isEnabled(LOG_INFO)) Logger::getInstance().log(LOG_INFO, std::string() + "[Engine] Respawn Event: " + event_name);
        if (engine_no_handlers_fast(event_name.c_str())) return;   // ★ 无 GIL 快路径
        PyGILState_STATE gstate = PyGILState_Ensure();

        constexpr size_t extra_count = sizeof...(Args);
        PyObject* args_list = PyList_New(1 + extra_count);
        if (!args_list) {
            PyErr_NoMemory();
            PyGILState_Release(gstate);
            return;
        }

        PyObject* py_respawn = convertToPythonObject(respawn);
        setListItem(args_list, 0, py_respawn);

        if constexpr (extra_count > 0) {
            addArgumentsToList(args_list, 1, std::forward<Args>(extra_args)...);
        }

        trigger_event(event_name.c_str(), args_list);
        Py_DECREF(args_list);

        PyGILState_Release(gstate);
    }
};

// 全局便捷函数模板
template<typename... Args>
void triggerPythonEvent(const std::string& event_name, Args&&... args) {
    PythonEventEngine engine;
    engine.trigger(event_name, std::forward<Args>(args)...);
}

// CommandOutput 专用全局便捷函数
inline void triggerCommandOutputPythonEvent(const std::string& event_name, const CommandOutput& output) {
    PythonEventEngine engine;
    engine.triggerCommandOutputEvent(event_name, output);
}

// CommandOutput 专用全局便捷函数 (带额外参数)
template<typename... Args>
void triggerCommandOutputPythonEvent(const std::string& event_name, const CommandOutput& output, Args&&... extra_args) {
    PythonEventEngine engine;
    engine.triggerCommandOutputEvent(event_name, output, std::forward<Args>(extra_args)...);
}

// ===== PlayerList 专用全局便捷函数 =====

// PlayerList 专用全局便捷函数
inline void triggerPlayerListPythonEvent(const std::string& event_name, const PlayerList& playerList) {
    PythonEventEngine engine;
    engine.triggerPlayerListEvent(event_name, playerList);
}

// PlayerList 专用全局便捷函数 (带额外参数)
template<typename... Args>
void triggerPlayerListPythonEvent(const std::string& event_name, const PlayerList& playerList, Args&&... extra_args) {
    PythonEventEngine engine;
    engine.triggerPlayerListEvent(event_name, playerList, std::forward<Args>(extra_args)...);
}

// PlayerListEntry 专用全局便捷函数
inline void triggerPlayerListEntryPythonEvent(const std::string& event_name, const PlayerListEntry& entry, bool isAdd) {
    PythonEventEngine engine;
    engine.triggerPlayerListEntryEvent(event_name, entry, isAdd);
}

// ===== Respawn 专用全局便捷函数 =====

// Respawn 专用全局便捷函数
inline void triggerRespawnPythonEvent(const std::string& event_name, const Respawn& respawn) {
    PythonEventEngine engine;
    engine.triggerRespawnEvent(event_name, respawn);
}

// Respawn 专用全局便捷函数 (带额外参数)
template<typename... Args>
void triggerRespawnPythonEvent(const std::string& event_name, const Respawn& respawn, Args&&... extra_args) {
    PythonEventEngine engine;
    engine.triggerRespawnEvent(event_name, respawn, std::forward<Args>(extra_args)...);
}

