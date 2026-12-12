#include <openssl/ec.h>
#include <openssl/ecdsa.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/err.h>
#include <string>
#include <vector>
#include <sstream>

#if defined(_MSC_VER)
#pragma warning(disable: 4996)
#endif
#pragma once
class ECDSA
{
public:
	// ES384 签名（P-384，输出 R‖S 各 48 字节）。
	// S40：ec_key 是**借用**引用 —— 函数内部自己 up_ref 一份交给 EVP_PKEY，
	// 返回前释放自己那份；调用方保留其原有所有权，无需也不应把 key 交给本函数回收。
	// （原实现用 EVP_PKEY_assign_EC_KEY 隐式接管，只有传 get1 引用时才不泄漏。）
	static std::string sign_es384(const std::string& data, const EC_KEY* ec_key);
	// S87：EVP_PKEY_AS_EC_KEY / EC_KEY_AS_EVP_PKEY 已删除（零调用点且语义错误，
	// 原因见 ECDSA.cpp 末尾注释）。
};

