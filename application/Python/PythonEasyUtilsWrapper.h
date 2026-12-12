#pragma once
#include "httplib.h"
#include <string>
#include <map>
// 见 Core/LoginAuth.h 同名注释：EasyUtils.h 的真身在 Crypto/，必须写显式路径。
#include "Crypto/EasyUtils.h"

// httplib 的 connection/read/write 超时默认是**无限**：目标不可达时请求会把调用线程
// 永久挂住，而本函数的调用方是插件（跑在 Python 线程上），挂住等于整个解释器停止响应。
// SSLClient 与 Client 是两个不同类但方法签名相同，用模板统一配置，避免两处漂移。
template <typename ClientT>
static void ApplyHttpTimeouts(ClientT& cli) {
    cli.set_connection_timeout(std::chrono::seconds(10));
    cli.set_read_timeout(std::chrono::seconds(30));
    cli.set_write_timeout(std::chrono::seconds(30));
    cli.set_tcp_nodelay(true);        // 小请求体 + 等响应的形态，关 Nagle 省一次延迟叠加
    cli.set_follow_location(false);   // 不跟随重定向：换对端会让上层拿到的来源不可控
}

class PyHttpLibWrapper
{
public:
    static std::string Request(
        const std::string& url,
        const std::string& data,
        const std::map<std::string, std::string>& headers)
    {
        // 解析 url: https://host:port/path
        std::string scheme, host, path;
        int port = 0;

        size_t scheme_end = url.find("://");
        if (scheme_end != std::string::npos) {
            scheme = url.substr(0, scheme_end);
            size_t host_start = scheme_end + 3;
            size_t path_start = url.find('/', host_start);
            std::string host_port;
            if (path_start != std::string::npos) {
                host_port = url.substr(host_start, path_start - host_start);
                path = url.substr(path_start);
            }
            else {
                host_port = url.substr(host_start);
                path = "/";
            }
            size_t colon = host_port.find(':');
            if (colon != std::string::npos) {
                host = host_port.substr(0, colon);
                // url 由 Python 插件传入：端口段非数字会让 stoi 抛异常，穿透 C 回调
                // 边界直接 terminate 整个进程。回退到 scheme 默认端口，与下面
                // 「没写端口」的分支行为对齐（此处不引入 Logger 依赖，静默回退）。
                try {
                    port = std::stoi(host_port.substr(colon + 1));
                }
                catch (const std::exception&) {
                    port = (scheme == "https") ? 443 : 80;
                }
            }
            else {
                host = host_port;
                port = (scheme == "https") ? 443 : 80;
            }
        }

        std::string content_type = "application/octet-stream";
        httplib::Headers h;
        for (auto& kv : headers) {
            if (kv.first == "Content-Type") {
                content_type = kv.second;
            }
            h.emplace(kv.first, kv.second);
        }
        if (scheme == "https") {
#ifdef CPPHTTPLIB_OPENSSL_SUPPORT
            httplib::SSLClient cli(host, port);
            cli.enable_server_certificate_verification(false);
            ApplyHttpTimeouts(cli);
            auto res = cli.Post(path.c_str(), h, data, content_type.c_str());
            if (res) return res->body;
            return "";
#else
            return "";
#endif
        }
        else {
            httplib::Client cli(host, port);
            ApplyHttpTimeouts(cli);
            auto res = cli.Post(path.c_str(), h, data, content_type.c_str());
            if (res) return res->body;
            return "";
        }
    }
};


#include <pybind11/pybind11.h>

namespace py = pybind11;

PYBIND11_MODULE(easy_utils, m) {
    m.def("ComputeDynamicToken", [](std::string Token, std::string Body, std::string Url) {
        return Easy::ComputeDynamicToken(Token, Body, Url);
        });
    m.def("HttpEncrypt", [](std::string in) {
        std::string out;
        Easy::HttpEncrypt(&out, &in);
        return py::bytes(out);
        });
    m.def("HttpDecrypt", [](std::string in) {
        std::string out;
        Easy::HttpDecrypt(&out, &in);
        return py::bytes(out);
        });
    m.def("encrypt", [](std::string in, int offset, int rounds) {
        // offset 决定挑选哪一组移位/常量表（合法域 [0,4]）。越界在 C++ 侧会读到表外内存，
        // 这里先在 Python 边界给出明确异常，避免插件拿到空串后无从判断原因。
        if (offset < 0 || offset >= 5) {
            throw py::value_error("encrypt: offset out of range [0,4]");
        }
        std::string out = Easy::encrypt(in, offset, rounds);
        return py::bytes(out);
        }, py::arg("data"), py::arg("offset"), py::arg("rounds"));
    m.def("Request", [](std::string url, std::string data, py::dict headers) {
        std::map<std::string, std::string> h;
        for (auto item : headers) {
            h[py::cast<std::string>(item.first)] = py::cast<std::string>(item.second);
        }
        // ⚠ 参数转换（py::dict 遍历 / py::cast）必须在持 GIL 时完成，所以先转换再放开；
        //   网络 I/O 期间放开 GIL：否则一次慢请求会把整个解释器（含全部事件回调线程）
        //   冻结到 TCP 超时为止。返回值的构造在作用域结束后进行，此时 GIL 已恢复。
        std::string out;
        {
            py::gil_scoped_release release;
            out = PyHttpLibWrapper::Request(url, data, h);
        }
        return py::bytes(out);
        });
}