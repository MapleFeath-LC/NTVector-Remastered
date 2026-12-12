#pragma once
//  Rotor —— rotor 密码机的纯 C++ 实现（与 application/Python/rotormodule.c 等价）
//  用途：网易 MCP 反作弊校验链的第一步 —— `_mcp_rotor_decrypt` 用

#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

class Rotor {
public:
    // 等价 `rotor.newrotor(key)`（默认 6 个转子）
    explicit Rotor(const std::string& key, int num_rotors = 6) { init(key, num_rotors); }

    // 等价 `rotor.newrotor(key).decrypt(data)`（真身 rotorobj_decrypt 传 doinit=TRUE）
    std::string decrypt(const std::string& data) {
        std::string buf = data;
        RTR_d_region(buf, true);
        return buf;
    }

    // 等价 `rotor.newrotor(key).encrypt(data)`（真身 rotorobj_encrypt 传 doinit=TRUE）
    std::string encrypt(const std::string& data) {
        std::string buf = data;
        RTR_e_region(buf, true);
        return buf;
    }

private:
    enum { kSize = 256 };

    int      seed_[3];
    int16_t  key_[5];              // ⚠ 必须是 signed short，见文件头说明
    bool     isinited_;
    int      rotors_;
    std::vector<uint8_t> e_rotor_;  // [rotors_][kSize]
    std::vector<uint8_t> d_rotor_;  // [rotors_][kSize]
    std::vector<uint8_t> positions_;
    std::vector<uint8_t> advances_;

    void init(const std::string& key, int num_rotors) {
        if (num_rotors <= 0) num_rotors = 6;
        rotors_ = num_rotors;
        seed_[0] = seed_[1] = seed_[2] = 0;
        for (int i = 0; i < 5; ++i) key_[i] = 0;
        isinited_ = false;
        e_rotor_.assign((size_t)rotors_ * kSize, 0);
        d_rotor_.assign((size_t)rotors_ * kSize, 0);
        positions_.assign((size_t)rotors_, 0);
        advances_.assign((size_t)rotors_, 0);
        // 真身里 set_key 先于 size/rotors 赋值，但 set_key 不读它们，顺序无关
        set_key(key);
    }

    void set_seed() {
        seed_[0] = (int)key_[0];
        seed_[1] = (int)key_[1];
        seed_[2] = (int)key_[2];
        isinited_ = false;
    }

    // Return the next random number in the range [0.0 .. 1.0)
    double r_random() {
        int x = seed_[0];
        int y = seed_[1];
        int z = seed_[2];

        x = 171 * (x % 177) - 2 * (x / 177);
        y = 172 * (y % 176) - 35 * (y / 176);
        z = 170 * (z % 178) - 63 * (z / 178);

        if (x < 0) x = x + 30269;
        if (y < 0) y = y + 30307;
        if (z < 0) z = z + 30323;

        seed_[0] = x;
        seed_[1] = y;
        seed_[2] = z;

        const double term = ((double)x / 30269.0) + ((double)y / 30307.0) + ((double)z / 30323.0);
        double val = term - std::floor(term);
        if (val >= 1.0) val = 0.0;
        return val;
    }

    int16_t r_rand(int16_t s) {
        return (int16_t)((int16_t)(r_random() * (double)s) % s);
    }

    void set_key(const std::string& key) {
        uint32_t k1 = 995, k2 = 576, k3 = 767, k4 = 671, k5 = 463;

        for (size_t i = 0; i < key.size(); ++i) {
            const uint32_t ki = (uint32_t)(uint8_t)key[i];   // Py_CHARMASK

            k1 = (((k1 << 3 | k1 >> 13) + ki) & 65535u);
            k2 = (((k2 << 3 | k2 >> 13) ^ ki) & 65535u);
            k3 = (((k3 << 3 | k3 >> 13) - ki) & 65535u);
            k4 = ((ki - (k4 << 3 | k4 >> 13)) & 65535u);
            k5 = (((k5 << 3 | k5 >> 13) ^ ~ki) & 65535u);
        }
        key_[0] = (int16_t)k1;
        key_[1] = (int16_t)(k2 | 1);   // 真身：key[1] = k2 | 1
        key_[2] = (int16_t)k3;
        key_[3] = (int16_t)k4;
        key_[4] = (int16_t)k5;

        set_seed();
    }

    void RTR_make_id_rotor(uint8_t* rtr) {
        for (int j = 0; j < kSize; ++j) rtr[j] = (uint8_t)j;
    }
    void RTR_e_rotors() { for (int i = 0; i < rotors_; ++i) RTR_make_id_rotor(&e_rotor_[(size_t)i * kSize]); }
    void RTR_d_rotors() {
        for (int i = 0; i < rotors_; ++i) {
            for (int j = 0; j < kSize; ++j) d_rotor_[(size_t)i * kSize + j] = (uint8_t)j;
        }
    }
    void RTR_positions() { for (int i = 0; i < rotors_; ++i) positions_[i] = 1; }
    void RTR_advances()  { for (int i = 0; i < rotors_; ++i) advances_[i] = 1; }

    // Permute the E rotor, and make the D rotor its inverse (Knuth)
    void RTR_permute_rotor(uint8_t* e, uint8_t* d) {
        int16_t i = (int16_t)kSize;
        int16_t q;
        uint8_t j;

        RTR_make_id_rotor(e);
        while (2 <= i) {
            q = r_rand(i);
            i--;
            j = e[q];
            e[q] = e[i];
            e[i] = j;
            d[j] = (uint8_t)i;
        }
        e[0] = e[0];
        d[e[0]] = 0;
    }

    void RTR_init() {
        set_seed();
        RTR_positions();
        RTR_advances();
        RTR_e_rotors();
        RTR_d_rotors();
        for (int i = 0; i < rotors_; ++i) {
            positions_[i] = (uint8_t)r_rand((int16_t)kSize);
            advances_[i]  = (uint8_t)(1 + (2 * (r_rand((int16_t)(kSize / 2)))));
            RTR_permute_rotor(&e_rotor_[(size_t)i * kSize], &d_rotor_[(size_t)i * kSize]);
        }
        isinited_ = true;
    }

    void RTR_advance() {
        for (int i = 0; i < rotors_; ++i) {
            const int temp = (int)positions_[i] + (int)advances_[i];
            positions_[i] = (uint8_t)(temp % kSize);
            if ((temp >= kSize) && (i < (rotors_ - 1))) {
                positions_[i + 1] = (uint8_t)(1 + positions_[i + 1]);   // 回绕成 0 是预期行为
            }
        }
    }

    uint8_t RTR_e_char(uint8_t p) {
        uint8_t tp = p;
        for (int i = 0; i < rotors_; ++i) {
            tp = e_rotor_[(size_t)i * kSize + (((int)positions_[i] ^ (int)tp) % kSize)];
        }
        RTR_advance();
        return tp;
    }

    uint8_t RTR_d_char(uint8_t c) {
        uint8_t tc = c;
        for (int i = rotors_ - 1; i >= 0; --i) {
            tc = (uint8_t)(((int)positions_[i] ^ (int)d_rotor_[(size_t)i * kSize + tc]) % kSize);
        }
        RTR_advance();
        return tc;
    }

    // 与真身 RTR_e_region(r, beg, len, doinit) 同签名、同语义
    void RTR_e_region(std::string& buf, bool doinit) {
        if (doinit || !isinited_) RTR_init();
        for (size_t i = 0; i < buf.size(); ++i) buf[i] = (char)RTR_e_char((uint8_t)buf[i]);
    }

    // 与真身 RTR_d_region(r, beg, len, doinit) 同签名、同语义
    void RTR_d_region(std::string& buf, bool doinit) {
        if (doinit || !isinited_) RTR_init();
        for (size_t i = 0; i < buf.size(); ++i) buf[i] = (char)RTR_d_char((uint8_t)buf[i]);
    }
};
