#pragma once
#include "openssl/aes.h"
#include "openssl/md5.h"
#include "random"
#include <sstream>
#include <algorithm>
#include <cstring>
#include <bitset>
#include <iostream>
#include <string>
#include <Base64Encoder.h>
#define IV_ASCII_BASE "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789"
#define BASE_16B "0123456789ABCDEF"
#define BASE_16 "0123456789abcdef"

#if defined(_MSC_VER)
#pragma warning(disable: 4996)
#endif
const unsigned char neteasehttpkey[16][16] = {
{0x60,0xF1,0xE0,0xD1,0xFD,0x63,0x53,0x62,0x43,0x07,0x47,0x21,0x5C,0xF1,0xC2,0xFF},
{0xEA,0x5B,0x62,0xD2,0x7D,0x03,0x38,0x37,0x48,0x52,0xC4,0xB9,0x46,0x9D,0x7A,0xC6},
{0x17,0x23,0x8D,0x55,0x50,0x1C,0x5F,0x02,0x0B,0x15,0x5F,0xB3,0x30,0x35,0x91,0xE6},
{0x8C,0x5C,0xEA,0xE0,0xF4,0x43,0xE0,0x06,0xA0,0x50,0x26,0x6F,0x73,0xAD,0xD5,0xB0},
{0x1C,0x02,0xCE,0x22,0xFB,0x22,0xF0,0xE7,0x20,0x60,0x21,0x74,0x18,0xF3,0x51,0xF3},
{0x9A,0x01,0x77,0x3F,0xEB,0xB0,0xCF,0xE0,0xEB,0xDB,0xF3,0x7F,0x4D,0x23,0xC2,0x7F},
{0x43,0xF3,0x23,0x00,0xBF,0x25,0x2C,0xC3,0x20,0xE2,0x57,0x2A,0xCE,0x76,0x63,0x67},
{0x07,0xF1,0x61,0x01,0x1B,0x31,0x01,0xF1,0xED,0x03,0x01,0x73,0x56,0x31,0xE7,0x34},
{0x04,0x54,0xE7,0x70,0x7A,0x5F,0x37,0x56,0x56,0x01,0xE1,0x00,0x40,0x60,0x60,0xAF},
{0x64,0x75,0x54,0xBA,0xD3,0x10,0x0C,0x43,0xC1,0x66,0x60,0xF0,0x02,0xCC,0x10,0xF3},
{0xE1,0x57,0x21,0x31,0x70,0xF8,0x42,0x38,0x20,0x32,0x56,0x42,0x65,0xB0,0xB0,0x43},
{0x91,0x4F,0xC5,0x93,0x11,0xB0,0x41,0x51,0x39,0x3E,0xF6,0x89,0x6A,0x84,0x76,0x36},
{0x07,0x10,0xC0,0x20,0x5D,0x22,0x42,0x37,0x02,0x53,0x23,0x26,0x5C,0x14,0x5F,0xA1},
{0x05,0x4E,0x6F,0x01,0x16,0x52,0x67,0x02,0x5C,0x31,0x11,0xF5,0x62,0xA9,0x21,0xE9},
{0x72,0x2D,0x17,0x89,0xE7,0x92,0xE2,0xCA,0x0D,0x53,0x22,0x21,0x1F,0xD0,0xF5,0xAE},
{0x91,0xF7,0xC7,0x51,0xFC,0xF6,0x71,0xF3,0x49,0x43,0x43,0x07,0x72,0x34,0x17,0x99}
};
const char Paddingion[16] = { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };
#include <cstdint>
#include <cstdlib>
#include <vector>
#include <stdexcept>

class Easy {
public:
	// 不把 `using namespace std;` 留在头文件里（会污染所有包含者）。
	// 也不能写成类作用域的 `using std::string;`：using-declaration 在类作用域
	// 只允许引入**基类**成员，命名空间成员必须在命名空间作用域引入（MSVC C2886）。
	// 这里用 alias declaration，只在本类作用域可见。
	using string = std::string;

	// 用于填充随机字节的函数
	static std::string fillRandomBytes(const std::string& text, size_t target_length) {
		if (target_length <= text.length()) {
			throw std::invalid_argument("Target length must be greater than original string length");
		}

		std::string result = text;
		result.reserve(target_length);

		size_t bytes_to_fill = target_length - text.length();

		// 本函数在「每条命令」热路径上（engine.command / py_tooldelta_shared）。
		// per-call 构造 random_device + mt19937 纯属浪费：改为每线程只建一次引擎，
		// 首次用一次真随机种子初始化。注意：输出仅用于命令关联 UUID，不是密钥材料，
		// 因此不需要每次重取熵（HttpEncrypt/GetRandomIV 那类密钥用途仍保持每次取真随机）。
		static thread_local std::mt19937 gen(std::random_device{}());
		std::uniform_int_distribution<int> dist(0, 255);

		for (size_t i = 0; i < bytes_to_fill; ++i) {
			result.push_back(static_cast<unsigned char>(dist(gen)));
		}

		return result;
	}
	static std::string to_binary_string(const std::string&str) {
		std::string binary;
		binary.reserve(str.size() * 8); // 每个字符8位+1空格

		for (const auto& ch : str) {
			unsigned char c = static_cast<unsigned char>(ch);
			for (int i = 7; i >= 0; --i) {
				binary += (c & (1 << i)) ? '1' : '0';
			}
		}

		return binary;
	}
    static std::string encrypt(const std::string& message, int offset, int rounds) {
        if (message.empty()) return {};

        // offset 是下面 shiftTable / constTable 的下标来源，合法域只到 shiftTable 的长度。
        // 越界会读到 .rdata 相邻内存（UB/崩溃），因此在这里硬性挡住（Python 侧还会再拦一次）。
        static const int kShiftTableLen = 5;
        if (offset < 0 || offset >= kShiftTableLen) return {};

        static const uint32_t shiftTable[] = { 0xD0A0601, 0xE090502, 0x30B0704, 0x50B0803, 0xE0B0701 };
        static const uint32_t constTable[] = {
            0xF61E2562, 0xC040B340, 0x265E5A51, 0xE9B6C7AA, 0xA4BEEA44, 0x4BDECFA9, 0xF6BB4B60, 0xBEBFBC70,
            0x655B59C3, 0x8F0CCC92, 0xFFEFF47D, 0x85845DD1, 0x289B7EC6, 0xEAA127FA, 0xD4EF3085, 0x04881D05,
            0x21E1CDE6, 0xC33707D6, 0xF4D50D87, 0x455A14ED, 0xF61E2562, 0xC040B340, 0x265E5A51, 0xE9B6C7AA,
            0xA4BEEA44, 0x4BDECFA9, 0xF6BB4B60, 0xBEBFBC70, 0x655B59C3, 0x8F0CCC92, 0xFFEFF47D, 0x85845DD1,
            0x289B7EC6, 0xEAA127FA, 0xD4EF3085, 0x04881D05, 0x21E1CDE6, 0xC33707D6, 0xF4D50D87, 0x455A14ED
        };

        // 填充字符串
        std::string padded = message;
        while (padded.length() % 4 != 0) padded += '0';

        // 分组处理
        std::vector<uint32_t> group;
        const uint8_t* bytes = reinterpret_cast<const uint8_t*>(padded.c_str());
        for (size_t i = 0; i < padded.length(); i += 4) {
            // S63：bytes[i] 是 uint8_t，参与 << 24 时提升为 int，最高位为 1 的值
            // （0x80..0xFF << 24）会溢出 int 的符号位 —— 有符号左移溢出是 UB（UBSan 报错）。
            // 全部先转 uint32_t 再移位。
            group.push_back((static_cast<uint32_t>(bytes[i]) << 24) |
                            (static_cast<uint32_t>(bytes[i + 1]) << 16) |
                            (static_cast<uint32_t>(bytes[i + 2]) << 8) |
                            static_cast<uint32_t>(bytes[i + 3]));
        }

        // 填充到64倍数
        while (group.size() % 64 != 0) group.push_back(0xABCDE987);

        uint32_t shiftBase = shiftTable[offset];
        uint32_t s0 = shiftBase & 0xFF, s1 = (shiftBase >> 8) & 0xFF;
        uint32_t s2 = (shiftBase >> 16) & 0xFF, s3 = (shiftBase >> 24) & 0xFF;

        int cb = offset * 4;
        uint32_t c0 = constTable[cb], c1 = constTable[cb + 1];
        uint32_t c2 = constTable[cb + 2], c3 = constTable[cb + 3];

        uint32_t hA = 0x67452301, hB = 0xEFCDAB89, hC = 0x98BADCFE, hD = 0x10325476;

        for (int r = 0; r < rounds; r++) {
            for (size_t i = 0; i < group.size(); i += 4) {
                uint32_t chunk = group[i];

                hA = hB + ((chunk + c0 + (hB & hC | hD & ~hB) + hA) << s0);
                hB = hB + ((hA + chunk + c1 + ((hC & ~hD) | (hD & hB))) << s1);
                hC = hB + ((hA + chunk + c2 + (hB ^ hD ^ hC)) << s2);
                hD = hB + ((hA + chunk + c3 + (hC ^ (hB | hD))) << s3);
            }
        }

        // 小端序输出：hA~hD 每轮右移取低字节。原写法 `result[i] = hA >> (i*8)` 是
        // uint32 → char 的隐式窄化，语义正确但每个 TU 报 4 条 C4244（全工程 320 条噪音，
        // 把 /W4 的其余真问题淹掉）。显式取低 8 位并声明意图。
        char result[16];
        for (int i = 0; i < 4; i++) {
            result[i]      = static_cast<char>(static_cast<uint8_t>(hA >> (i * 8)));
            result[i + 4]  = static_cast<char>(static_cast<uint8_t>(hB >> (i * 8)));
            result[i + 8]  = static_cast<char>(static_cast<uint8_t>(hC >> (i * 8)));
            result[i + 12] = static_cast<char>(static_cast<uint8_t>(hD >> (i * 8)));
        }
        return std::string(result, 16);
    }
	// 返回随机 IV（按值返回，避免调用方 new/delete 配对的泄漏风险）。
	// IV_ASCII_BASE 为 62 个 ASCII 字符（A-Z/a-z/0-9），因此下标取值域是 [0,61]。
	static std::string GetRandomIV(int length) {
		std::string result;
		if (length <= 0)
			return result;
		result.reserve(static_cast<size_t>(length));
		std::random_device seed;
		std::ranlux48 engine(seed());
		std::uniform_int_distribution<> distrib(0, 61);
		for (int i = 0; i < length; i++) {
			result += IV_ASCII_BASE[distrib(engine)];
		}
		return result;
	}
	static std::string StringToHex(const std::string& data,bool B = false)
	{
		std::string hex;
		if (B)
			hex = BASE_16B;
		else
			hex = BASE_16;
		std::stringstream ss;
		size_t leng = data.size();
		for (std::string::size_type i = 0; i < leng; ++i)
			ss << hex[(unsigned char)data[i] >> 4] << hex[(unsigned char)data[i] & 0xf];
		return ss.str();
	}
	static std::string HexToString(const std::string& hex) {
		if (hex.length() % 2 != 0) {
			throw std::invalid_argument("Hex string must have even length");
		}

		std::string result;
		result.reserve(hex.length() / 2);

		for (size_t i = 0; i < hex.length(); i += 2) {
			std::string byteString = hex.substr(i, 2);
			char byte = static_cast<char>(strtol(byteString.c_str(), nullptr, 16));
			if (byte == 0 && byteString != "00") {
				throw std::invalid_argument("Invalid hex character in input");
			}
			result.push_back(byte);
		}

		return result;
	}
	// 字节串 -> 十六进制字符串（大小写由 B 选）。
	//
	// 原来这个实现有**两份逐行等价的副本**：一个收 const std::string&
	// 、一个收 const char*（名字带 _s 后缀）83 token 完全相同。两处都用
	// std::stringstream 逐字节拼（每字节两次 operator<< 加一次布局分配），而这个函数
	// 在登录链上每次请求都要跑。
	//
	// 现在只保留 const char* 作为唯一实现（所有调用点已经传指针），
	// std::string 版一行转发；内部改成一次 reserve + 直写，不再走 stringstream。
	static std::string StringToHex_s(const char* data, int length, bool B = false)
	{
		static const char* kLower = BASE_16;
		static const char* kUpper = BASE_16B;
		const char* hex = B ? kUpper : kLower;
		std::string out;
		if (length <= 0) return out;
		out.resize((size_t)length * 2);
		for (int i = 0; i < length; ++i) {
			const unsigned char c = (unsigned char)data[i];
			out[(size_t)i * 2]     = hex[c >> 4];
			out[(size_t)i * 2 + 1] = hex[c & 0xf];
		}
		return out;
	}
	static std::string StringToHex(const std::string& data, int length, bool B = false)
	{
		return StringToHex_s(data.data(), length, B);
	}
    static void ComputeDynamicToken(const string& Token, const string& body, const string& url, string* result) {
        // 契约取 Token 的前 16 字节。不能无条件写死 16：Token 短于 16 时会读越界
        //（MD5Token 由 CLI/JSON 传入，长度不受本函数控制）。
        string params = StringToHex_s(Token.data(), (int)std::min<size_t>(Token.size(), 16));
        params.append(body);
        params.append("0eGsBkhl");
        params.append(url);
        unsigned char md[16];
        // 计算 MD5 值

        MD5((unsigned char*)params.data(), params.length(), md);
        string md5hex = StringToHex_s((char*)md, 16);
        string data = to_binary_string(md5hex);
        data = data.substr(0, 256);
        string out = data.substr(6, data.length() - 6) + data.substr(0, 6);
        for (int i = 0; i < 32; i++)
        {
            string text2 = out.substr(i * 8, 8);
            char b = 0;
            for (int j = 0; j < 8; j++)
            {
                if (text2[7 - j] == '1')
                {
                    b = (char)((int)b | (1 << j));
                }
            }
            md5hex[i] = (char)(b ^ md5hex[i]);
        }
        char* output = new char[md5hex.length() * 2 + 6];
        Base64Encoding((const unsigned char*)md5hex.data(), (int)md5hex.length(), output);
        md5hex = output;
        delete[] output;
        md5hex = md5hex.substr(0, 16);
        for (int i = 0;i < md5hex.length();i++) {
            if (md5hex[i] == '+')
                md5hex[i] = 'm';
            if (md5hex[i] == '/')
                md5hex[i] = 'o';
        }
        md5hex += '1';
        result->assign(md5hex);
    }
    static std::string ComputeDynamicToken(string Token, string body, string url) {
        string params = Token.data();
        params.append(body);
        params.append("0eGsBkhl");
        params.append(url);
        unsigned char md[16];
        // 计算 MD5 值

        MD5((unsigned char*)params.data(), params.length(), md);
        string md5hex = StringToHex_s((char*)md, 16);
        string data = to_binary_string(md5hex);
        data = data.substr(0, 256);
        string out = data.substr(6, data.length() - 6) + data.substr(0, 6);
        for (int i = 0; i < 32; i++)
        {
            string text2 = out.substr(i * 8, 8);
            char b = 0;
            for (int j = 0; j < 8; j++)
            {
                if (text2[7 - j] == '1')
                {
                    b = (char)((int)b | (1 << j));
                }
            }
            md5hex[i] = (char)(b ^ md5hex[i]);
        }
        char* output = new char[md5hex.length() * 2 + 6];
        Base64Encoding((const unsigned char*)md5hex.data(), (int)md5hex.length(), output);
        md5hex = output;
        delete[] output;
        md5hex = md5hex.substr(0, 16);
        for (int i = 0;i < md5hex.length();i++) {
            if (md5hex[i] == '+')
                md5hex[i] = 'm';
            if (md5hex[i] == '/')
                md5hex[i] = 'o';
        }
        md5hex += '1';
        return md5hex;
    }
	static void HttpEncrypt(string* out, string* in) {
		string pad = GetRandomIV(16);
		string inputdata = *in;
		inputdata.append(pad);
		int body_length = (int)inputdata.length();
		int length = 0;
		int m = body_length % 16;
		if (m == 0) {
			length = (body_length / 16) * 16;
		}
		else
		{
			length = (body_length / 16 + 1) * 16;
			// S63：原来只补 16-m-1 个字节，最后一个字节靠 std::string 末尾隐含的
			// '\0'（data()[size()]）凑数 —— 那是越界读，换缓冲类型即失效。
			// Paddingion 本身就是 16 个 0x00，直接补齐 16-m 字节，
			// 与「补 16-m-1 个 0 + 隐含 '\0'」产生的明文字节完全相同。
			inputdata.append(Paddingion, 16 - m);
		}
		unsigned char* oute = (unsigned char*)malloc(length + 17);
		if (oute == NULL) {
			free(oute);
			return;
		}
		// 无需 memset：下方 16 字节 IV + length 字节密文 + 1 字节密钥索引
		// 会确定性写满整个 length+17 缓冲，清零是无效写（与本项目既有约定一致）。

		AES_KEY encrypt_key;
		int min = 0, max = 15;
		std::random_device seed;
		std::ranlux48 engine(seed());
		std::uniform_int_distribution<> distrib(min, max);
		int random = distrib(engine);
		// S63：AES_set_encrypt_key 返回非 0 表示密钥长度/指针非法；原实现不检查返回值，
		// 后续用未初始化的 AES_KEY 做 CBC 会得到垃圾密文。失败时按「产出为空」收口。
		if (AES_set_encrypt_key((unsigned char*)neteasehttpkey[random], 128, &encrypt_key) != 0) {
			free(oute);
			return;
		}
		string iv = GetRandomIV(16);
		memcpy(oute, iv.data(), 16);
		unsigned char* outdata = (unsigned char*)malloc(length);
		if (outdata != NULL) {
			// 无需 memset：length 是 16 的整数倍，AES_cbc_encrypt 会精确写满 length 字节。
			AES_cbc_encrypt((unsigned char*)inputdata.data(), outdata, length, &encrypt_key, (unsigned char*)iv.data(), AES_ENCRYPT);
			memcpy(oute + 16, outdata, length);
			// 末字节是填充长度标记：低 4 位固定 12，高 4 位随机。
			oute[length + 16] = static_cast<unsigned char>(((random << 4) + 12) & 0xFF);
			out->assign((char*)oute, length + 17);
			free(outdata);
			free(oute);
		}
		else
		{
			free(outdata);
			free(oute);
		}
	}

	static void HttpDecrypt(string* out, string* in) {
		if (!out || !in) return;
		string data = *in;
		const size_t inlen = data.size();

		// ---- 先完成全部长度/来源校验，再计算派生量 ----
		// 把 aeslen = inlen - 17 放到校验之后：inlen 为 0 时会下溢。
		if (inlen < 33) {
			return;
		}
		if (inlen % 16 != 1) {
			return;
		}
		const size_t aeslen = inlen - 17;

		// ---- 密钥索引校验：neteasehttpkey[16][16] 的合法下标是 0..15 ----
		// keya 是 unsigned char，右移结果非负，下界分支是死代码。
		unsigned char keya = (unsigned char)data[inlen - 1];
		const int keyp = keya >> 4;
		if (keyp < 0 || keyp >= 16) {
			return;
		}

		char aeskey[16];
		memcpy(aeskey, (char*)neteasehttpkey[keyp], 16);
		char aesiv[16];
		memcpy(aesiv, data.data(), 16);

		AES_KEY aes_key;
		if (AES_set_decrypt_key((const unsigned char*)aeskey, 128, &aes_key) != 0) {
			return;
		}

		// ---- 用 vector 管理缓冲，替代裸 new[]/delete[] ----
		// 原先每个提前 return 都要记得 delete[]；改为 RAII 后不存在泄漏路径。
		std::vector<char> indata(aeslen);
		std::vector<char> outdata(aeslen);
		memcpy(indata.data(), data.data() + 16, aeslen);

		AES_cbc_encrypt((const unsigned char*)indata.data(),
			(unsigned char*)outdata.data(),
			aeslen,
			&aes_key,
			(unsigned char*)aesiv,
			AES_DECRYPT);

		// ---- 统计尾部 0 字节（PKCS7 padding 的简化处理）----
		// 用 size_t 并显式做下界检查，避免读到 outdata[-1]。
		size_t dst_index = 0;
		size_t index = aeslen;
		int c = 0;
		while (index > 0 && c <= 16) {
			if (outdata[index - 1] == 0) {
				++dst_index;
				--index;
			}
			else {
				break;
			}
			++c;
		}

		// ---- 长度计算必须防下溢 ----
		// assign 的第二个参数是 size_type（无符号），负数会转成约 2^64 的巨值。
		if (dst_index + 128 > aeslen) {
			return;
		}
		out->assign(outdata.data(), aeslen - dst_index - 128);
		// 解除PKCS7Padding填充
		return;
	}
	static std::string encrypt_with_tail(const std::string& input) {
		if (input.empty()) {
			return "";
		}

		try {
			// 获取随机填充
			std::string pad = GetRandomIV(16);
			if (pad.length() != 16) {
				return "";
			}

			std::string inputdata = input;
			inputdata.append(pad);

			// 计算填充长度 - 零填充到16字节倍数
			size_t body_length = inputdata.length();
			size_t m = body_length % 16;
			size_t length = (m == 0) ? body_length : ((body_length / 16 + 1) * 16);

			// 零填充
			if (m != 0) {
				inputdata.append(16 - m, '\0');
			}

			// 分配输出缓冲区
			std::vector<unsigned char> oute(length + 17, 0);

			// 设置加密密钥
			AES_KEY encrypt_key;
			std::random_device seed;
			std::ranlux48 engine(seed());
			std::uniform_int_distribution<> distrib(0, 15);
			int random = distrib(engine);

			if (AES_set_encrypt_key(neteasehttpkey[random], 128, &encrypt_key) != 0) {
				return "";
			}

			// 获取随机IV
			std::string iv = GetRandomIV(16);
			if (iv.length() != 16) {
				return "";
			}

			// 复制IV到输出
			memcpy(oute.data(), iv.c_str(), 16);

			// 加密数据
			std::vector<unsigned char> outdata(length, 0);
			AES_cbc_encrypt(
				reinterpret_cast<const unsigned char*>(inputdata.data()),
				outdata.data(),
				length,
				&encrypt_key,
				(unsigned char*)(iv.data()),
				AES_ENCRYPT
			);

			// 组合输出
			memcpy(oute.data() + 16, outdata.data(), length);
			oute[length + 16] = static_cast<unsigned char>((random << 4) + 4);

			return std::string(reinterpret_cast<const char*>(oute.data()), length + 17);

		}
		catch (const std::exception&) {
			return "";
		}
	}

	static std::string decrypt_with_tail(const std::string& input) {
		if (input.empty()) {
			return "";
		}

		try {
			// 输入验证
			size_t inlen = input.length();
			if (inlen < 33) {
				return "";
			}

			if (inlen % 16 != 1) {
				return "";
			}

			size_t aeslen = inlen - 17;
			if (aeslen <= 0 || aeslen % 16 != 0) {
				return "";
			}

			// 提取密钥索引
			unsigned char keya = static_cast<unsigned char>(input[inlen - 1]);
			int keyp = keya >> 4;

			if (keyp >= 16 || keyp < 0) {
				return "";
			}

			// 设置解密密钥
			unsigned char aeskey[16];
			memcpy(aeskey, neteasehttpkey[keyp], 16);

			AES_KEY aes_key;
			if (AES_set_decrypt_key(aeskey, 128, &aes_key) != 0) {
				return "";
			}

			// 提取IV
			unsigned char aesiv[16];
			memcpy(aesiv, input.data(), 16);

			// 分配缓冲区
			std::vector<unsigned char> indata(aeslen);
			std::vector<unsigned char> outdata(aeslen);

			// 复制加密数据
			memcpy(indata.data(), input.data() + 16, aeslen);

			// 解密数据
			AES_cbc_encrypt(
				indata.data(),
				outdata.data(),
				aeslen,
				&aes_key,
				aesiv,
				AES_DECRYPT
			);

			// 移除零填充 - 从末尾开始移除连续的零字节
			size_t data_length = aeslen;
			for (int i = (int)aeslen - 1; i >= 0; --i) {
				if (outdata[i] == 0) {
					data_length--;
				}
				else {
					break;
				}

				// 安全限制：最多移除16个字节的填充
				if (aeslen - data_length >= 16) {
					break;
				}
			}

			// 验证解密后的数据长度
			if (data_length <= 16) { // 至少应该包含原始数据+16字节随机填充
				return "";
			}

			// 移除尾部的16字节随机填充
			if (data_length < 16) {
				return "";
			}
			data_length -= 16;

			return std::string(reinterpret_cast<const char*>(outdata.data()), data_length);

		}
		catch (const std::exception&) {
			return "";
		}
	}
	static std::string base64url_decode_s(const std::string& input) {
		std::string base64 = input;

		// 替换URL安全的字符
		for (auto& c : base64) {
			if (c == '-') c = '+';
			if (c == '_') c = '/';
		}

		// 添加填充字符
		switch (base64.size() % 4) {
		case 2: base64 += "=="; break;
		case 3: base64 += "="; break;
		}
		return base64;
	}
	static std::string base64url_encode_s(const std::string& input) {
		std::string base64 = input;

		// 替换URL安全的字符
		for (auto& c : base64) {
			if (c == '+') c = '-';
			if (c == '/') c = '_';
		}

		// 删除尾部填充字符。注意：不能写成 while(true) 里裸取 base64[len-1]——
		// 空串时 size_t(-1) 回绕越界，全 '=' 串时会一直减到 0 以下。用 len>0 夹住。
		size_t len = base64.size();
		while (len > 0 && base64[len - 1] == '=') len--;
		base64.resize(len);
		return base64;
	}
	static bool split_jwt(const std::string& jwt, std::string& header, std::string& payload, std::string& signature) {
		size_t dot1 = jwt.find('.');
		size_t dot2 = jwt.rfind('.');

		if (dot1 == std::string::npos || dot2 == std::string::npos || dot1 == dot2) {
			return false;
		}

		header = jwt.substr(0, dot1);
		payload = jwt.substr(dot1 + 1, dot2 - dot1 - 1);
		signature = jwt.substr(dot2 + 1);

		return true;
	}

	static std::string convertToPEM(const std::string& key,
		const std::string& header = "-----BEGIN PUBLIC KEY-----",
		const std::string& footer = "-----END PUBLIC KEY-----",
		int lineWidth = 64) {
		std::string pem = header + "\n";

		// 按固定宽度分割密钥
		for (size_t i = 0; i < key.size(); i += lineWidth) {
			pem += key.substr(i, lineWidth) + "\n";
		}

		pem += footer;
		return pem;
	}

	// 将PEM格式转换为单行密钥
	static std::string convertFromPEM(const std::string& pem) {
		std::string key;
		size_t beginPos = pem.find("-----BEGIN");
		size_t endPos = pem.find("-----END");

		if (beginPos == std::string::npos || endPos == std::string::npos) {
			return pem; // 如果不是PEM格式，原样返回
		}

		// 找到第一个换行符后的内容
		size_t keyStart = pem.find('\n', beginPos) + 1;
		size_t keyEnd = pem.rfind('\n', endPos);

		if (keyStart >= keyEnd) {
			return ""; // 无效格式
		}

		std::string keyContent = pem.substr(keyStart, keyEnd - keyStart);

		// 移除所有换行符和空格
		keyContent.erase(std::remove(keyContent.begin(), keyContent.end(), '\n'), keyContent.end());
		keyContent.erase(std::remove(keyContent.begin(), keyContent.end(), '\r'), keyContent.end());
		keyContent.erase(std::remove(keyContent.begin(), keyContent.end(), ' '), keyContent.end());

		return keyContent;
	}
};