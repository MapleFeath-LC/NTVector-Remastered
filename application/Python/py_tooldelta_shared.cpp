#define _HAS_STD_BYTE 0
#include <Python.h>
#include <string>
#include <vector>
#include <stdint.h>
#include <cstddef>
#include "py_tooldelta_shared.h"
#include "ClientInstance.h"
#include "EasyUtils.h"
#include "json/json.h"

extern "C" void FreeMem(void* p);

PyObject* td_pystr_or_none(const char* s) {
    if (!s) Py_RETURN_NONE;
    return PyUnicode_FromString(s);
}

PyObject* td_take_pystr_and_free(char* s) {
    if (!s) Py_RETURN_NONE;
    PyObject* r = PyUnicode_FromString(s);
    FreeMem(s);
    return r;
}

std::string td_gen_uuid_16() {
    std::string padding;
    return Easy::fillRandomBytes(padding, 16);
}

std::string td_gen_uuid_36() {
    std::string s = td_gen_uuid_16();
    std::string hex;
    static const char* hx = "0123456789abcdef";
    for (size_t i = 0; i < s.size(); i++) {
        unsigned char c = (unsigned char)s[i];
        hex.push_back(hx[(c >> 4) & 0xF]);
        hex.push_back(hx[c & 0xF]);
    }
    if (hex.size() < 32) {
        while (hex.size() < 32) hex.push_back('0');
    }
    std::string out;
    out.reserve(36);
    out.append(hex, 0, 8);
    out.push_back('-');
    out.append(hex, 8, 4);
    out.push_back('-');
    out.append(hex, 12, 4);
    out.push_back('-');
    out.append(hex, 16, 4);
    out.push_back('-');
    out.append(hex, 20, 12);
    return out;
}

PyObject* td_parse_pos_json_to_tuple(const char* jsonStr) {
    if (!jsonStr || !*jsonStr) Py_RETURN_NONE;
    Json::Reader r;
    Json::Value root;
    if (!r.parse(jsonStr, root)) Py_RETURN_NONE;
    double x = root.isMember("x") ? root["x"].asDouble() : 0.0;
    double y = root.isMember("y") ? root["y"].asDouble() : 0.0;
    double z = root.isMember("z") ? root["z"].asDouble() : 0.0;
    return Py_BuildValue("(ddd)", x, y, z);
}
