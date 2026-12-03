#include "xy_lm.h"
#include "darts.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>
#include <vector>

extern "C" {
    extern const uint8_t _binary_xy_embedded_bin_start[];
    extern const uint8_t _binary_xy_embedded_bin_end[];
}

namespace xy {

namespace {

// 频次 >= 1000 视为用户手动添加的快捷短语，不参与时间衰减
constexpr int CUSTOM_PHRASE_BASE_FREQ = 1000;
constexpr size_t MAX_BUCKET_ENTRIES = 24;
constexpr size_t MAX_RECORD_BUCKET_ENTRIES = 16;
constexpr size_t MAX_MAP_KEYS = 5000;

struct UserMemoryEntry {
    std::string word;
    int frequency;
    int64_t last_used_timestamp;
};

static std::mutex g_lm_mutex;
static Darts::DoubleArray g_lm_trie;
static int g_mmap_fd = -1;
static void *g_mmap_addr = nullptr;
static size_t g_mmap_size = 0;
static bool g_lm_loaded = false;
static std::atomic<bool> g_lm_is_embedded{false};
static std::string g_lm_path;
static uint32_t g_lm_da_size = 0;

#pragma pack(push, 1)
struct EmbHeader {
    char magic[8];             // "XYEMB001"
    uint32_t version;          // 1
    uint32_t total_size;
    uint32_t lm_offset;
    uint32_t lm_units;
    uint32_t dict_py_offset;
    uint32_t dict_py_units;
    uint32_t dict_word_offset;
    uint32_t dict_word_units;
    uint32_t dict_data_offset;
    uint32_t dict_data_size;
    uint32_t reserved[2];
};
#pragma pack(pop)

static std::mutex g_user_mem_mutex;
static std::unordered_map<std::string, std::vector<UserMemoryEntry>> g_user_memory;
static std::unordered_map<std::string, std::vector<UserMemoryEntry>> g_user_pinyin_memory;
static std::unordered_map<std::string, int64_t> g_suppressed_words;
static std::string g_storage_path;

static std::atomic<bool> g_aggressive_long_phrase{true};

inline std::string clean_pinyin_string(const char *pinyin) {
    std::string s;
    if (!pinyin) return s;
    for (const char *p = pinyin; *p; ++p) {
        unsigned char c = static_cast<unsigned char>(*p);
        if (c > 0x20 && c < 0x7F && c != '\'' && c != '-') {
            s.push_back(static_cast<char>(std::tolower(c)));
        }
    }
    return s;
}

inline std::string trim_whitespace(const std::string &str) {
    size_t first = str.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return "";
    size_t last = str.find_last_not_of(" \t\r\n");
    return str.substr(first, last - first + 1);
}

inline uint32_t next_utf8_codepoint(const char *&p, const char *end) {
    if (p >= end) return 0;
    uint8_t c = static_cast<uint8_t>(*p++);
    if (c < 0x80) return c;
    if ((c & 0xE0) == 0xC0) {
        if (p >= end) return c;
        uint8_t c2 = static_cast<uint8_t>(*p++);
        return ((c & 0x1F) << 6) | (c2 & 0x3F);
    }
    if ((c & 0xF0) == 0xE0) {
        if (p + 1 >= end) {
            p = end;
            return c;
        }
        uint8_t c2 = static_cast<uint8_t>(*p++);
        uint8_t c3 = static_cast<uint8_t>(*p++);
        return ((c & 0x0F) << 12) | ((c2 & 0x3F) << 6) | (c3 & 0x3F);
    }
    if ((c & 0xF8) == 0xF0) {
        if (p + 2 >= end) {
            p = end;
            return c;
        }
        uint8_t c2 = static_cast<uint8_t>(*p++);
        uint8_t c3 = static_cast<uint8_t>(*p++);
        uint8_t c4 = static_cast<uint8_t>(*p++);
        return ((c & 0x07) << 18) | ((c2 & 0x3F) << 12) | ((c3 & 0x3F) << 6) | (c4 & 0x3F);
    }
    return c;
}

inline void append_codepoint_to_utf8(std::string &out, uint32_t cp) {
    if (cp < 0x80) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

std::string encode_octagram(const std::string &utf8_str) {
    char buf[128];
    char *e = buf;
    char *buf_end = buf + sizeof(buf) - 8;
    std::string overflow;

    const char *p = utf8_str.data();
    const char *end = p + utf8_str.size();

    while (p < end) {
        if (e >= buf_end) {
            overflow.append(buf, e - buf);
            e = buf;
        }

        uint32_t u = next_utf8_codepoint(p, end);
        if (u < 0x80) {
            *e++ = (u == 0) ? static_cast<char>(0xE0) : static_cast<char>(u);
        } else if (u >= 0x4000 && u < 0xA000) {
            if ((u & 0xFF) == 0) {
                *e++ = static_cast<char>(0xE1);
                *e++ = static_cast<char>((u >> 8) + 0x40);
            } else {
                *e++ = static_cast<char>((u >> 8) + 0x40);
                *e++ = static_cast<char>(u & 0xFF);
            }
        } else {
            int bits = 32;
            uint32_t u_tmp = u;
            while (bits > 0 && (u_tmp & 0xFE000000) == 0) {
                bits -= 7;
                u_tmp <<= 7;
            }
            int bytes_to_encode = (bits + 6) / 7;
            *e++ = static_cast<char>(0xE0 | bytes_to_encode);
            while (bytes_to_encode > 0) {
                --bytes_to_encode;
                *e++ = static_cast<char>(((u_tmp >> 25) & 0x7F) | 0x80);
                u_tmp <<= 7;
            }
        }
    }

    if (!overflow.empty()) {
        overflow.append(buf, e - buf);
        return overflow;
    }
    return std::string(buf, e - buf);
}

std::string decode_octagram(const std::string &enc_bytes) {
    std::string out;
    size_t offset = 0;
    size_t len = enc_bytes.size();
    const uint8_t *data = reinterpret_cast<const uint8_t *>(enc_bytes.data());
    while (offset < len) {
        uint8_t b0 = data[offset];
        if (b0 < 0x80) {
            append_codepoint_to_utf8(out, b0);
            offset += 1;
        } else if ((b0 & 0xF0) == 0xE0) {
            uint8_t count = (b0 & 0x0F);
            if (count == 0) {
                append_codepoint_to_utf8(out, 0);
                offset += 1;
            } else if (count == 1 && offset + 1 < len) {
                uint32_t u = (static_cast<uint32_t>(data[offset + 1]) - 0x40) << 8;
                append_codepoint_to_utf8(out, u);
                offset += 2;
            } else if (offset + count < len) {
                uint32_t val = 0;
                for (size_t i = 1; i <= count; ++i) {
                    val = (val << 7) | (data[offset + i] & 0x7F);
                }
                append_codepoint_to_utf8(out, val >> 3);
                offset += count + 1;
            } else {
                break;
            }
        } else if (offset + 1 < len) {
            uint8_t b1 = data[offset + 1];
            uint32_t u = ((static_cast<uint32_t>(b0) - 0x40) << 8) | b1;
            append_codepoint_to_utf8(out, u);
            offset += 2;
        } else {
            break;
        }
    }
    return out;
}

int64_t current_time_millis() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()
    ).count();
}

// 判定分句边界字符（保留 '_' 供测试键与标识符使用）
inline bool is_boundary_codepoint(uint32_t cp) {
    if (cp <= 0x20 || cp == 0x00A0 || cp == 0x3000) return true;
    if (cp >= 0x21 && cp <= 0x2F) return true;
    if (cp >= 0x3A && cp <= 0x40) return true;
    if (cp >= 0x5B && cp <= 0x60 && cp != '_') return true;
    if (cp >= 0x7B && cp <= 0x7E) return true;
    if (cp >= 0x2000 && cp <= 0x206F) return true;
    if (cp >= 0x3000 && cp <= 0x303F) return true;
    if (cp >= 0xFF00 && cp <= 0xFF0F) return true;
    if (cp >= 0xFF1A && cp <= 0xFF20) return true;
    if (cp >= 0xFF3B && cp <= 0xFF40) return true;
    if (cp >= 0xFF5B && cp <= 0xFF65) return true;
    return false;
}

inline size_t utf8_char_length(const char *s) {
    if (!s) return 0;
    size_t count = 0;
    while (*s) {
        if ((static_cast<unsigned char>(*s) & 0xC0) != 0x80) {
            count++;
        }
        s++;
    }
    return count;
}

inline bool has_non_ascii_chars(const std::string &s) {
    for (unsigned char c : s) {
        if (c >= 0x80) return true;
    }
    return false;
}

// 清理上下文触发键首尾的空白与分句标点
std::string sanitize_context_key(const std::string &raw) {
    const char *p = raw.data();
    const char *end = p + raw.size();
    size_t first_valid = std::string::npos;
    size_t last_valid_end = 0;

    while (p < end) {
        size_t pos = static_cast<size_t>(p - raw.data());
        uint32_t cp = next_utf8_codepoint(p, end);
        size_t next_pos = static_cast<size_t>(p - raw.data());
        if (!is_boundary_codepoint(cp)) {
            if (first_valid == std::string::npos) {
                first_valid = pos;
            }
            last_valid_end = next_pos;
        }
    }
    if (first_valid == std::string::npos || last_valid_end <= first_valid) {
        return "";
    }
    return raw.substr(first_valid, last_valid_end - first_valid);
}

// 提取当前分句末尾的字级后缀片段（从长到短排列）
std::vector<std::string> extract_context_tails(const std::string &ctx, size_t max_char_count = 4) {
    std::vector<std::string> tails;
    if (ctx.empty() || max_char_count == 0) return tails;

    size_t last_boundary_end = 0;
    const char *p = ctx.data();
    const char *end = p + ctx.size();
    while (p < end) {
        uint32_t cp = next_utf8_codepoint(p, end);
        if (is_boundary_codepoint(cp)) {
            last_boundary_end = static_cast<size_t>(p - ctx.data());
        }
    }

    if (last_boundary_end >= ctx.size()) {
        return tails;
    }

    std::string seg = ctx.substr(last_boundary_end);
    std::vector<size_t> char_indices;
    p = seg.data();
    end = p + seg.size();
    while (p < end) {
        char_indices.push_back(static_cast<size_t>(p - seg.data()));
        next_utf8_codepoint(p, end);
    }
    char_indices.push_back(seg.size());

    size_t total_chars = char_indices.size() - 1;
    size_t take = std::min(total_chars, max_char_count);

    for (size_t len = take; len >= 1; --len) {
        size_t start_byte = char_indices[total_chars - len];
        tails.push_back(seg.substr(start_byte));
    }

    return tails;
}

bool load_embedded_model_locked() {
    const uint8_t *ptr = _binary_xy_embedded_bin_start;
    const uint8_t *end = _binary_xy_embedded_bin_end;
    if (!ptr || !end || end <= ptr) return false;

    size_t emb_size = static_cast<size_t>(end - ptr);
    if (emb_size < sizeof(EmbHeader)) return false;
    if (std::memcmp(ptr, "XYEMB001", 8) != 0) return false;

    const EmbHeader *hdr = reinterpret_cast<const EmbHeader *>(ptr);
    if (hdr->version != 1) return false;

    if (hdr->lm_offset > 0 && hdr->lm_units > 0 &&
        static_cast<size_t>(hdr->lm_offset) + static_cast<size_t>(hdr->lm_units) * 4 <= emb_size) {
        g_lm_trie.set_array(ptr + hdr->lm_offset, hdr->lm_units);
        g_lm_loaded = true;
        g_lm_is_embedded.store(true, std::memory_order_relaxed);
        g_lm_path = "[内置核心引擎]";
        g_lm_da_size = hdr->lm_units;
    }

    return true;
}

bool load_lm_file_locked(const std::string &file_path) {
    if (file_path.empty()) return false;
    if (g_lm_loaded && g_lm_path == file_path) {
        return true;
    }

    int fd = open(file_path.c_str(), O_RDONLY);
    if (fd < 0) return false;

    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size < 44) {
        close(fd);
        return false;
    }

    size_t file_size = static_cast<size_t>(st.st_size);
    void *mapped = mmap(nullptr, file_size, PROT_READ, MAP_SHARED, fd, 0);
    if (mapped == MAP_FAILED) {
        close(fd);
        return false;
    }

    const char *ptr = static_cast<const char *>(mapped);
    if (std::strncmp(ptr, "Rime::Grammar/", 14) != 0) {
        munmap(mapped, file_size);
        close(fd);
        return false;
    }

    uint32_t da_size = *reinterpret_cast<const uint32_t *>(ptr + 36);
    int32_t offset_rel = *reinterpret_cast<const int32_t *>(ptr + 40);
    if (offset_rel < -40) {
        munmap(mapped, file_size);
        close(fd);
        return false;
    }
    size_t expected_offset = static_cast<size_t>(40 + offset_rel);

    // 拒绝零长度与未对齐的 trie 数据
    if (da_size == 0 || expected_offset < 44 || (expected_offset & 3) != 0 ||
        expected_offset + static_cast<size_t>(da_size) * 4 > file_size) {
        munmap(mapped, file_size);
        close(fd);
        return false;
    }

    if (g_mmap_addr) {
        munmap(g_mmap_addr, g_mmap_size);
        g_mmap_addr = nullptr;
    }
    if (g_mmap_fd >= 0) {
        close(g_mmap_fd);
        g_mmap_fd = -1;
    }

    g_mmap_fd = fd;
    g_mmap_addr = mapped;
    g_mmap_size = file_size;
    g_lm_path = file_path;
    g_lm_da_size = da_size;

    g_lm_trie.set_array(ptr + expected_offset, da_size);
    g_lm_loaded = true;
    g_lm_is_embedded.store(false, std::memory_order_relaxed);

    return true;
}

struct PrecomputedTail {
    size_t node_pos;
    float tail_weight;
};

std::vector<PrecomputedTail> prepare_lm_tails(const std::vector<std::string> &tails) {
    std::vector<PrecomputedTail> out;
    if (!g_lm_loaded || tails.empty()) return out;
    out.reserve(tails.size());

    for (size_t t = 0; t < tails.size(); ++t) {
        std::string enc_tail = encode_octagram(tails[t]);
        if (enc_tail.empty()) continue;

        size_t node_pos = 0;
        size_t key_pos = 0;
        g_lm_trie.traverse(enc_tail.c_str(), node_pos, key_pos, enc_tail.length());
        if (key_pos == enc_tail.length()) {
            float tail_weight = 1.0f + 0.15f * static_cast<float>(tails.size() - t);
            out.push_back({node_pos, tail_weight});
        }
    }
    return out;
}

float query_lm_ngram_prepared(const std::vector<PrecomputedTail> &prep_tails, const std::string &cand) {
    if (!g_lm_loaded || prep_tails.empty() || cand.empty()) return 0.0f;

    std::string enc_cand = encode_octagram(cand);
    if (enc_cand.empty()) return 0.0f;
    // 无匹配转移时只做轻度惩罚：过重的惩罚会让无历史上下文的生僻路径反超
    float best_score = -5.0f;

    size_t cand_len = utf8_char_length(cand.c_str());

    for (const auto &pt : prep_tails) {
        Darts::DoubleArray::result_pair_type results[8];
        size_t n = g_lm_trie.commonPrefixSearch(enc_cand.c_str(), results, 8, enc_cand.length(), pt.node_pos);

        for (size_t i = 0; i < n && i < 8; ++i) {
            float raw_scaled = static_cast<float>(results[i].value) / 10000.0f;
            if (results[i].length == enc_cand.length()) {
                raw_scaled += 2.5f;
                if (cand_len > 2) {
                    raw_scaled += static_cast<float>(cand_len - 2) * 0.4f;
                }
            }
            float score = raw_scaled * pt.tail_weight;
            if (score > best_score) {
                best_score = score;
            }
        }
    }
    return best_score;
}

struct NextWordScore {
    std::string word;
    int value;
};

void dfs_next_words(
    const Darts::DoubleArray &trie,
    size_t node_pos,
    std::string &current_bytes,
    int depth,
    int max_depth,
    int &visited_count,
    int max_visited,
    std::vector<NextWordScore> &candidates
) {
    if (depth > max_depth || visited_count >= max_visited) return;
    visited_count++;

    const auto *array_units = static_cast<const Darts::Details::DoubleArrayUnit *>(trie.array());
    auto unit = array_units[node_pos];

    if (!current_bytes.empty() && unit.has_leaf()) {
        size_t leaf_pos = node_pos ^ unit.offset();
        if (leaf_pos < trie.size()) {
            auto leaf_unit = array_units[leaf_pos];
            int val = leaf_unit.value();
            std::string dec = decode_octagram(current_bytes);
            if (!dec.empty()) {
                candidates.push_back({dec, val});
            }
        }
    }

    if (depth == max_depth) return;

    for (int b = 0; b < 256; ++b) {
        size_t next_pos = node_pos ^ unit.offset() ^ static_cast<unsigned int>(b);
        if (next_pos < trie.size()) {
            auto next_unit = array_units[next_pos];
            if (next_unit.label() == static_cast<unsigned int>(b)) {
                current_bytes.push_back(static_cast<char>(b));
                dfs_next_words(trie, next_pos, current_bytes, depth + 1, max_depth, visited_count, max_visited, candidates);
                current_bytes.pop_back();
            }
        }
        if (visited_count >= max_visited) break;
    }
}

static void save_user_memory_locked() {
    if (g_storage_path.empty()) return;
    std::string tmp_path = g_storage_path + ".tmp";
    {
        std::ofstream ofs(tmp_path, std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) return;

        uint32_t magic = 0x58595533u; // 小端写入，文件头字节为 "3UYX"
        ofs.write(reinterpret_cast<const char *>(&magic), sizeof(magic));

        auto write_map = [&ofs](const std::unordered_map<std::string, std::vector<UserMemoryEntry>> &m) {
            uint32_t valid_keys = 0;
            for (const auto &pair : m) {
                if (!pair.first.empty() && pair.first != "^" && pair.first.size() <= 512 && !pair.second.empty()) {
                    ++valid_keys;
                }
            }
            ofs.write(reinterpret_cast<const char *>(&valid_keys), sizeof(valid_keys));
            for (const auto &pair : m) {
                if (pair.first.empty() || pair.first == "^" || pair.first.size() > 512 || pair.second.empty()) {
                    continue;
                }
                uint16_t key_len = static_cast<uint16_t>(pair.first.size());
                ofs.write(reinterpret_cast<const char *>(&key_len), sizeof(key_len));
                ofs.write(pair.first.data(), key_len);

                uint16_t list_size = static_cast<uint16_t>(std::min<size_t>(pair.second.size(), 255));
                ofs.write(reinterpret_cast<const char *>(&list_size), sizeof(list_size));
                for (size_t i = 0; i < list_size; ++i) {
                    const auto &item = pair.second[i];
                    uint16_t w_len = static_cast<uint16_t>(std::min<size_t>(item.word.size(), 2048));
                    ofs.write(reinterpret_cast<const char *>(&w_len), sizeof(w_len));
                    ofs.write(item.word.data(), w_len);
                    ofs.write(reinterpret_cast<const char *>(&item.frequency), sizeof(item.frequency));
                    ofs.write(reinterpret_cast<const char *>(&item.last_used_timestamp), sizeof(item.last_used_timestamp));
                }
            }
        };

        write_map(g_user_pinyin_memory);
        write_map(g_user_memory);

        uint32_t sup_size = static_cast<uint32_t>(g_suppressed_words.size());
        ofs.write(reinterpret_cast<const char *>(&sup_size), sizeof(sup_size));
        for (const auto &kv : g_suppressed_words) {
            uint16_t w_len = static_cast<uint16_t>(std::min<size_t>(kv.first.size(), 2048));
            ofs.write(reinterpret_cast<const char *>(&w_len), sizeof(w_len));
            ofs.write(kv.first.data(), w_len);
            ofs.write(reinterpret_cast<const char *>(&kv.second), sizeof(kv.second));
        }

        ofs.flush();
        if (!ofs.good()) {
            ofs.close();
            std::remove(tmp_path.c_str());
            return;
        }
    }
    if (std::rename(tmp_path.c_str(), g_storage_path.c_str()) != 0) {
        std::remove(tmp_path.c_str());
    }
}

} // namespace

void init_lm(const char *storage_dir, const char *custom_model_path) {
    {
        std::lock_guard<std::mutex> lm_lock(g_lm_mutex);
        load_embedded_model_locked();
        if (custom_model_path && std::strlen(custom_model_path) > 0) {
            if (access(custom_model_path, R_OK) == 0) {
                load_lm_file_locked(custom_model_path);
            }
        } else if (!g_lm_loaded && storage_dir && std::strlen(storage_dir) > 0) {
            std::string priv_model = std::string(storage_dir) + "/xy_lm.bin";
            if (access(priv_model.c_str(), R_OK) == 0) {
                load_lm_file_locked(priv_model);
            }
        }
    }

    {
        std::lock_guard<std::mutex> mem_lock(g_user_mem_mutex);
        g_user_memory.clear();
        g_user_pinyin_memory.clear();
        g_suppressed_words.clear();
        g_storage_path.clear();

        if (storage_dir && std::strlen(storage_dir) > 0) {
            g_storage_path = std::string(storage_dir) + "/xy_user_dict.dat";
        }

        std::string load_path = g_storage_path;
        if (!load_path.empty() && access(load_path.c_str(), R_OK) != 0) {
            std::string legacy_path = std::string(storage_dir) + "/xy_user_lm.dat";
            if (access(legacy_path.c_str(), R_OK) == 0) {
                load_path = legacy_path;
            }
        }

        if (!load_path.empty()) {
            std::ifstream ifs(load_path, std::ios::binary);
            if (ifs.is_open()) {
                uint32_t magic = 0;
                ifs.read(reinterpret_cast<char *>(&magic), sizeof(magic));
                if (ifs.good() && (magic == 0x58595533u || magic == 0x5859554Eu)) {
                    auto read_map = [&ifs](std::unordered_map<std::string, std::vector<UserMemoryEntry>> &target_map, bool is_ctx_map) {
                        uint32_t map_size = 0;
                        ifs.read(reinterpret_cast<char *>(&map_size), sizeof(map_size));
                        if (!ifs.good() || map_size > 20000) return;

                        for (uint32_t i = 0; i < map_size && ifs.good(); ++i) {
                            uint16_t key_len = 0;
                            ifs.read(reinterpret_cast<char *>(&key_len), sizeof(key_len));
                            if (!ifs.good() || key_len > 512) break;
                            std::string key(key_len, '\0');
                            if (key_len > 0) {
                                ifs.read(&key[0], key_len);
                            }

                            uint16_t list_size = 0;
                            ifs.read(reinterpret_cast<char *>(&list_size), sizeof(list_size));
                            if (!ifs.good() || list_size > 256) break;

                            std::vector<UserMemoryEntry> list;
                            list.reserve(list_size);
                            for (uint16_t j = 0; j < list_size && ifs.good(); ++j) {
                                uint16_t w_len = 0;
                                ifs.read(reinterpret_cast<char *>(&w_len), sizeof(w_len));
                                if (!ifs.good() || w_len > 2048) break;
                                std::string word(w_len, '\0');
                                if (w_len > 0) {
                                    ifs.read(&word[0], w_len);
                                }
                                int freq = 0;
                                int64_t ts = 0;
                                ifs.read(reinterpret_cast<char *>(&freq), sizeof(freq));
                                ifs.read(reinterpret_cast<char *>(&ts), sizeof(ts));
                                if (ifs.good() && !word.empty() && freq > 0) {
                                    list.push_back({word, freq, ts});
                                }
                            }
                            if (!key.empty() && (!is_ctx_map || key != "^") && !list.empty()) {
                                target_map[key] = std::move(list);
                            }
                        }
                    };

                    read_map(g_user_pinyin_memory, false);
                    read_map(g_user_memory, true);

                    if (magic == 0x58595533u && ifs.good()) {
                        uint32_t sup_size = 0;
                        ifs.read(reinterpret_cast<char *>(&sup_size), sizeof(sup_size));
                        if (ifs.good() && sup_size <= 20000) {
                            for (uint32_t i = 0; i < sup_size && ifs.good(); ++i) {
                                uint16_t w_len = 0;
                                ifs.read(reinterpret_cast<char *>(&w_len), sizeof(w_len));
                                if (!ifs.good() || w_len > 2048) break;
                                std::string word(w_len, '\0');
                                if (w_len > 0) {
                                    ifs.read(&word[0], w_len);
                                }
                                int64_t ts = 0;
                                ifs.read(reinterpret_cast<char *>(&ts), sizeof(ts));
                                if (ifs.good() && !word.empty() &&
                                    g_suppressed_words.size() < MAX_MAP_KEYS) {
                                    g_suppressed_words[word] = ts;
                                }
                            }
                        }
                    }
                } else if (ifs.good() && magic == 0x5859554Du) {
                    uint32_t map_size = 0;
                    ifs.read(reinterpret_cast<char *>(&map_size), sizeof(map_size));
                    if (ifs.good() && map_size <= 20000) {
                        for (uint32_t i = 0; i < map_size && ifs.good(); ++i) {
                            uint16_t key_len = 0;
                            ifs.read(reinterpret_cast<char *>(&key_len), sizeof(key_len));
                            if (!ifs.good() || key_len > 512) break;
                            std::string key(key_len, '\0');
                            if (key_len > 0) {
                                ifs.read(&key[0], key_len);
                            }

                            uint16_t list_size = 0;
                            ifs.read(reinterpret_cast<char *>(&list_size), sizeof(list_size));
                            if (!ifs.good() || list_size > 256) break;
                            std::vector<UserMemoryEntry> list;
                            list.reserve(list_size);
                            for (uint16_t j = 0; j < list_size && ifs.good(); ++j) {
                                uint16_t w_len = 0;
                                ifs.read(reinterpret_cast<char *>(&w_len), sizeof(w_len));
                                if (!ifs.good() || w_len > 2048) break;
                                std::string word(w_len, '\0');
                                if (w_len > 0) {
                                    ifs.read(&word[0], w_len);
                                }
                                int freq = 0;
                                int64_t ts = 0;
                                ifs.read(reinterpret_cast<char *>(&freq), sizeof(freq));
                                ifs.read(reinterpret_cast<char *>(&ts), sizeof(ts));
                                if (ifs.good() && !word.empty() && freq > 0) {
                                    list.push_back({word, freq, ts});
                                }
                            }
                            if (!key.empty() && key != "^" && !list.empty()) {
                                g_user_memory[key] = std::move(list);
                            }
                        }
                    }
                }
            }
        }
    }
}

std::string get_lm_info() {
    std::lock_guard<std::mutex> lock(g_lm_mutex);
    if (g_lm_loaded) {
        return "核心引擎就绪: " + g_lm_path + " (" + std::to_string(g_lm_da_size) + " 单元)";
    }
    return "核心引擎未载入";
}

bool is_lm_ready() {
    std::lock_guard<std::mutex> lock(g_lm_mutex);
    return g_lm_loaded;
}

std::vector<std::string> query_user_candidates(const char *code, const char *context, int max_results) {
    std::vector<std::string> results;
    if (max_results <= 0) return results;

    std::string clean_code = clean_pinyin_string(code);
    std::string ctx_str(context ? context : "");
    std::vector<std::string> tails = ctx_str.empty() ? std::vector<std::string>{} : extract_context_tails(ctx_str, 8);

    std::lock_guard<std::mutex> lock(g_user_mem_mutex);
    int64_t now = current_time_millis();

    struct ScoredUserCand {
        std::string word;
        float score;
    };
    std::vector<ScoredUserCand> candidates;

    // 手动快捷短语（频率基准值以上）始终优先于自学习词条
    auto score_of = [](const UserMemoryEntry &e, float mult) -> float {
        if (e.frequency >= CUSTOM_PHRASE_BASE_FREQ) {
            return 1000000.0f + static_cast<float>(e.frequency) * 0.001f;
        }
        return static_cast<float>(e.frequency) * mult;
    };

    if (!clean_code.empty()) {
        // 1. 编码精确匹配（若同时命中前文语境记忆则叠加语境权重，但不混入非当前编码的词条）
        auto it = g_user_pinyin_memory.find(clean_code);
        if (it != g_user_pinyin_memory.end()) {
            for (const auto &entry : it->second) {
                if (g_suppressed_words.find(entry.word) != g_suppressed_words.end()) continue;
                int64_t ts = (entry.last_used_timestamp > 0) ? entry.last_used_timestamp : now;
                double days = std::max(0.0, static_cast<double>(now - ts) / (1000.0 * 86400.0));
                float half_life = (entry.frequency >= CUSTOM_PHRASE_BASE_FREQ)
                    ? 1.0f
                    : std::pow(0.5f, static_cast<float>(days / 30.0));
                float score = score_of(entry, 20.0f) * half_life;

                for (const auto &tail : tails) {
                    auto ctx_it = g_user_memory.find(tail);
                    if (ctx_it == g_user_memory.end()) continue;
                    for (const auto &ctx_entry : ctx_it->second) {
                        if (ctx_entry.word == entry.word) {
                            score += static_cast<float>(std::min(ctx_entry.frequency, 50)) * 15.0f;
                            break;
                        }
                    }
                }
                candidates.push_back({entry.word, score});
            }
        }

        // 2. 编码前缀匹配：当输入编码长度 >= 2 时，补充召回前缀匹配的自定义快捷短语
        if (clean_code.size() >= 2) {
            for (const auto &pair : g_user_pinyin_memory) {
                const std::string &k = pair.first;
                if (k.size() > clean_code.size() &&
                    k.compare(0, clean_code.size(), clean_code) == 0) {
                    for (const auto &entry : pair.second) {
                        if (entry.frequency < CUSTOM_PHRASE_BASE_FREQ) continue;
                        if (g_suppressed_words.find(entry.word) != g_suppressed_words.end()) continue;
                        candidates.push_back({entry.word, score_of(entry, 8.0f)});
                    }
                }
            }
        }
    } else if (!tails.empty()) {
        // 闲置态（无正在输入的编码）下：仅召回用户显式配置的 @上下文 快捷短语
        for (const auto &tail : tails) {
            auto it = g_user_memory.find(tail);
            if (it == g_user_memory.end()) continue;
            for (const auto &entry : it->second) {
                if (entry.frequency < CUSTOM_PHRASE_BASE_FREQ) continue;
                if (g_suppressed_words.find(entry.word) != g_suppressed_words.end()) continue;
                if (ctx_str.size() >= entry.word.size() &&
                    ctx_str.compare(ctx_str.size() - entry.word.size(), entry.word.size(), entry.word) == 0) {
                    continue;
                }
                candidates.push_back({entry.word, score_of(entry, 15.0f)});
            }
        }
    }

    std::stable_sort(candidates.begin(), candidates.end(), [](const ScoredUserCand &a, const ScoredUserCand &b) {
        return a.score > b.score;
    });

    for (const auto &c : candidates) {
        if (!c.word.empty() && std::find(results.begin(), results.end(), c.word) == results.end()) {
            results.push_back(c.word);
            if (static_cast<int>(results.size()) >= max_results) break;
        }
    }
    return results;
}

void set_long_phrase_aggressive(bool aggressive) {
    g_aggressive_long_phrase.store(aggressive, std::memory_order_relaxed);
}

void sync_user_memory() {
    std::lock_guard<std::mutex> lock(g_user_mem_mutex);
    if (g_storage_path.empty()) return;

    int64_t now = current_time_millis();
    constexpr int64_t THIRTY_DAYS_MS = 30LL * 86400LL * 1000LL;

    auto decay_map = [now](std::unordered_map<std::string, std::vector<UserMemoryEntry>> &m, bool is_ctx_map) {
        for (auto it = m.begin(); it != m.end();) {
            if (it->first.empty() || (is_ctx_map && it->first == "^")) {
                it = m.erase(it);
                continue;
            }
            auto &list = it->second;
            for (auto entry_it = list.begin(); entry_it != list.end();) {
                if (entry_it->last_used_timestamp <= 0) {
                    entry_it->last_used_timestamp = now;
                } else if (entry_it->frequency < CUSTOM_PHRASE_BASE_FREQ) {
                    int64_t elapsed = now - entry_it->last_used_timestamp;
                    if (elapsed >= THIRTY_DAYS_MS) {
                        int64_t steps = elapsed / THIRTY_DAYS_MS;
                        if (steps >= 16) {
                            entry_it->frequency = 0;
                        } else {
                            entry_it->frequency >>= static_cast<int>(steps);
                            entry_it->last_used_timestamp += steps * THIRTY_DAYS_MS;
                        }
                    }
                }
                if (entry_it->frequency <= 0) {
                    entry_it = list.erase(entry_it);
                } else {
                    ++entry_it;
                }
            }
            if (list.empty()) {
                it = m.erase(it);
            } else {
                ++it;
            }
        }
    };

    decay_map(g_user_pinyin_memory, false);
    decay_map(g_user_memory, true);

    save_user_memory_locked();
}

void clear_user_memory() {
    std::lock_guard<std::mutex> lock(g_user_mem_mutex);
    g_user_memory.clear();
    g_user_pinyin_memory.clear();
    g_suppressed_words.clear();
    save_user_memory_locked();
}

std::string export_user_memory_tsv() {
    std::lock_guard<std::mutex> lock(g_user_mem_mutex);

    struct ExportRow {
        char type;
        std::string key;
        std::string word;
        int freq;
        int64_t ts;
    };
    std::vector<ExportRow> rows;

    for (const auto &pair : g_user_pinyin_memory) {
        if (pair.first.empty()) continue;
        for (const auto &entry : pair.second) {
            if (!entry.word.empty() && entry.frequency > 0) {
                rows.push_back({'P', pair.first, entry.word, entry.frequency, entry.last_used_timestamp});
            }
        }
    }

    for (const auto &pair : g_user_memory) {
        if (pair.first.empty() || pair.first == "^") continue;
        for (const auto &entry : pair.second) {
            if (!entry.word.empty() && entry.frequency > 0) {
                rows.push_back({'C', pair.first, entry.word, entry.frequency, entry.last_used_timestamp});
            }
        }
    }

    for (const auto &kv : g_suppressed_words) {
        if (!kv.first.empty()) {
            rows.push_back({'S', "*", kv.first, -1, kv.second});
        }
    }

    std::sort(rows.begin(), rows.end(), [](const ExportRow &a, const ExportRow &b) {
        bool a_custom = (a.freq >= CUSTOM_PHRASE_BASE_FREQ);
        bool b_custom = (b.freq >= CUSTOM_PHRASE_BASE_FREQ);
        if (a_custom != b_custom) return a_custom > b_custom;
        if (a.type != b.type) {
            if (a.type == 'P') return true;
            if (b.type == 'P') return false;
            return a.type < b.type;
        }
        if (a.freq != b.freq) return a.freq > b.freq;
        return a.ts > b.ts;
    });

    // 字段内不能出现分隔符/换行，否则导入会串列
    auto sanitize_field = [](const std::string &s) {
        std::string out(s);
        for (char &c : out) {
            if (c == '\t' || c == '\n' || c == '\r') c = ' ';
        }
        return out;
    };

    std::ostringstream oss;
    if (!rows.empty()) {
        oss << "# XY_USER_LEXICON_TSV_V1\n";
    }
    for (const auto &r : rows) {
        oss << r.type << '\t' << sanitize_field(r.key) << '\t' << sanitize_field(r.word)
            << '\t' << r.freq << '\t' << r.ts << '\n';
    }
    return oss.str();
}

static bool tsv_has_valid_entry(const char *tsv_data) {
    if (!tsv_data) return false;
    std::istringstream iss(tsv_data);
    std::string line;
    while (std::getline(iss, line)) {
        line = trim_whitespace(line);
        if (line.empty() || line[0] == '#') continue;

        std::vector<std::string> cols;
        std::stringstream ss(line);
        std::string item;
        while (std::getline(ss, item, '\t')) {
            cols.push_back(trim_whitespace(item));
        }

        char type_upper = 0;
        if (cols.size() >= 3 && cols[0].size() == 1) {
            char c = static_cast<char>(std::toupper(static_cast<unsigned char>(cols[0][0])));
            if (c == 'P' || c == 'C' || c == 'S') type_upper = c;
        }
        if (type_upper != 0) {
            if (cols[2].empty()) continue;
            if (type_upper == 'S') return true;
            if (type_upper == 'P' && !clean_pinyin_string(cols[1].c_str()).empty()) return true;
            if (type_upper == 'C' && !sanitize_context_key(cols[1]).empty()) return true;
            continue;
        }

        std::string k_part;
        std::string w_part;
        if (cols.size() == 2) {
            k_part = cols[0];
            w_part = cols[1];
        } else {
            size_t sp = line.find_first_of(" \t");
            if (sp != std::string::npos) {
                k_part = trim_whitespace(line.substr(0, sp));
                w_part = trim_whitespace(line.substr(sp + 1));
            }
        }
        if (!k_part.empty() && !w_part.empty()) {
            if (k_part[0] == '@' && k_part.size() > 1 &&
                !sanitize_context_key(k_part.substr(1)).empty()) {
                return true;
            }
            if (k_part == "!" || k_part == "-") return true;
            if (!clean_pinyin_string(k_part.c_str()).empty()) return true;
            if (has_non_ascii_chars(k_part) && !sanitize_context_key(k_part).empty()) return true;
        } else if ((line[0] == '!' || line[0] == '-') && line.size() > 1) {
            if (!trim_whitespace(line.substr(1)).empty()) return true;
        }
    }
    return false;
}

int import_user_memory_tsv(const char *tsv_data, bool merge) {
    if (!tsv_data) return 0;
    // 覆盖导入前先确认至少有一条有效记录，空/坏 TSV 不能把现有词库清空
    if (!merge && !tsv_has_valid_entry(tsv_data)) return 0;

    std::lock_guard<std::mutex> lock(g_user_mem_mutex);
    if (!merge) {
        g_user_pinyin_memory.clear();
        g_user_memory.clear();
        g_suppressed_words.clear();
    }

    int64_t now = current_time_millis();
    int imported_count = 0;

    auto upsert_entry = [](std::unordered_map<std::string, std::vector<UserMemoryEntry>> &map_ref,
                           const std::string &k, const std::string &w, int freq, int64_t ts) {
        if (k.empty() || k.size() > 512 || w.empty() || w.size() > 2048) return;
        if (map_ref.find(k) == map_ref.end() && map_ref.size() >= MAX_MAP_KEYS) return;
        auto &list = map_ref[k];
        for (auto &item : list) {
            if (item.word == w) {
                item.frequency = std::max(item.frequency, freq);
                item.last_used_timestamp = std::max(item.last_used_timestamp, ts);
                return;
            }
        }
        if (list.size() >= MAX_BUCKET_ENTRIES) {
            auto min_it = std::min_element(list.begin(), list.end(), [](const UserMemoryEntry &a, const UserMemoryEntry &b) {
                return a.frequency < b.frequency;
            });
            if (min_it != list.end() && min_it->frequency < freq) {
                *min_it = {w, freq, ts};
            }
        } else {
            list.push_back({w, freq, ts});
        }
    };

    std::istringstream iss(tsv_data);
    std::string line;
    while (std::getline(iss, line)) {
        line = trim_whitespace(line);
        if (line.empty() || line[0] == '#') continue;

        std::vector<std::string> cols;
        std::stringstream ss(line);
        std::string item;
        while (std::getline(ss, item, '\t')) {
            cols.push_back(trim_whitespace(item));
        }

        char type_upper = 0;
        if (cols.size() >= 3 && cols[0].size() == 1) {
            char c = static_cast<char>(std::toupper(static_cast<unsigned char>(cols[0][0])));
            if (c == 'P' || c == 'C' || c == 'S') {
                type_upper = c;
            }
        }

        if (type_upper != 0) {
            std::string key = cols[1];
            std::string word = cols[2];
            if (word.empty()) continue;

            int freq = 1;
            if (cols.size() >= 4 && !cols[3].empty()) {
                try { freq = std::stoi(cols[3]); } catch (...) { freq = 1; }
            }
            int64_t ts = now;
            if (cols.size() >= 5 && !cols[4].empty()) {
                try {
                    int64_t parsed_ts = std::stoll(cols[4]);
                    ts = (parsed_ts > 0) ? parsed_ts : now;
                } catch (...) {
                    ts = now;
                }
            }

            if (type_upper == 'S') {
                if (word.size() <= 2048 &&
                    (g_suppressed_words.count(word) || g_suppressed_words.size() < MAX_MAP_KEYS)) {
                    g_suppressed_words[word] = ts;
                    ++imported_count;
                }
            } else if (type_upper == 'P') {
                std::string clean_k = clean_pinyin_string(key.c_str());
                if (!clean_k.empty()) {
                    upsert_entry(g_user_pinyin_memory, clean_k, word, std::max(1, freq), ts);
                    ++imported_count;
                }
            } else if (type_upper == 'C') {
                std::string clean_ctx = sanitize_context_key(key);
                if (!clean_ctx.empty()) {
                    upsert_entry(g_user_memory, clean_ctx, word, std::max(1, freq), ts);
                    ++imported_count;
                }
            }
        } else {
            // 兼容简易两列格式: "编码\t词条"、"编码 词条"、"@上下文 词条"、"!坏词"
            std::string k_part;
            std::string w_part;
            if (cols.size() == 2) {
                k_part = cols[0];
                w_part = cols[1];
            } else {
                size_t sp = line.find_first_of(" \t");
                if (sp != std::string::npos) {
                    k_part = trim_whitespace(line.substr(0, sp));
                    w_part = trim_whitespace(line.substr(sp + 1));
                }
            }
            if (!k_part.empty() && !w_part.empty()) {
                if (k_part[0] == '@' && k_part.size() > 1) {
                    std::string clean_ctx = sanitize_context_key(k_part.substr(1));
                    if (!clean_ctx.empty()) {
                        upsert_entry(g_user_memory, clean_ctx, w_part, CUSTOM_PHRASE_BASE_FREQ, now);
                        ++imported_count;
                    }
                } else if (k_part == "!" || k_part == "-") {
                    if (w_part.size() <= 2048 &&
                        (g_suppressed_words.count(w_part) || g_suppressed_words.size() < MAX_MAP_KEYS)) {
                        g_suppressed_words[w_part] = now;
                        ++imported_count;
                    }
                } else {
                    std::string clean_k = clean_pinyin_string(k_part.c_str());
                    if (!clean_k.empty()) {
                        upsert_entry(g_user_pinyin_memory, clean_k, w_part, CUSTOM_PHRASE_BASE_FREQ, now);
                        ++imported_count;
                    } else if (has_non_ascii_chars(k_part)) {
                        std::string clean_ctx = sanitize_context_key(k_part);
                        if (!clean_ctx.empty()) {
                            upsert_entry(g_user_memory, clean_ctx, w_part, CUSTOM_PHRASE_BASE_FREQ, now);
                            ++imported_count;
                        }
                    }
                }
            } else if ((line[0] == '!' || line[0] == '-') && line.size() > 1) {
                std::string sup_w = trim_whitespace(line.substr(1));
                if (!sup_w.empty() && sup_w.size() <= 2048 &&
                    (g_suppressed_words.count(sup_w) || g_suppressed_words.size() < MAX_MAP_KEYS)) {
                    g_suppressed_words[sup_w] = now;
                    ++imported_count;
                }
            }
        }
    }

    if (imported_count > 0 || !merge) {
        save_user_memory_locked();
    }
    return imported_count;
}

bool add_user_custom_phrase(const char *trigger_key, const char *word, bool is_context_trigger) {
    if (!trigger_key || !word) return false;
    std::string w = trim_whitespace(word);
    std::string k = trim_whitespace(trigger_key);
    if (w.empty() || k.empty() || w.size() > 2048 || k.size() > 512) return false;

    std::lock_guard<std::mutex> lock(g_user_mem_mutex);
    int64_t now = current_time_millis();

    g_suppressed_words.erase(w);

    bool use_context = is_context_trigger || k[0] == '@' ||
                       (clean_pinyin_string(k.c_str()).empty() && has_non_ascii_chars(k));

    if (use_context) {
        if (!k.empty() && k[0] == '@') {
            k = k.substr(1);
        }
        std::string clean_ctx = sanitize_context_key(k);
        if (clean_ctx.empty()) return false;
        if (g_user_memory.find(clean_ctx) == g_user_memory.end() &&
            g_user_memory.size() >= MAX_MAP_KEYS) return false;

        auto &list = g_user_memory[clean_ctx];
        for (auto &entry : list) {
            if (entry.word == w) {
                entry.frequency = std::max(entry.frequency, CUSTOM_PHRASE_BASE_FREQ);
                entry.last_used_timestamp = now;
                save_user_memory_locked();
                return true;
            }
        }
        if (list.size() >= MAX_BUCKET_ENTRIES) return false;
        list.push_back({w, CUSTOM_PHRASE_BASE_FREQ, now});
        save_user_memory_locked();
        return true;
    } else {
        std::string clean_k = clean_pinyin_string(k.c_str());
        if (clean_k.empty()) return false;
        if (g_user_pinyin_memory.find(clean_k) == g_user_pinyin_memory.end() &&
            g_user_pinyin_memory.size() >= MAX_MAP_KEYS) return false;

        auto &list = g_user_pinyin_memory[clean_k];
        for (auto &entry : list) {
            if (entry.word == w) {
                entry.frequency = std::max(entry.frequency, CUSTOM_PHRASE_BASE_FREQ);
                entry.last_used_timestamp = now;
                save_user_memory_locked();
                return true;
            }
        }
        if (list.size() >= MAX_BUCKET_ENTRIES) return false;
        list.push_back({w, CUSTOM_PHRASE_BASE_FREQ, now});
        save_user_memory_locked();
        return true;
    }
}

bool remove_user_memory_entry(const char *type, const char *key, const char *word, bool suppress_bad_word) {
    if (!word || !*word) return false;
    std::string target_word(word);
    std::string target_key(key ? key : "");
    std::string type_str(type ? type : "*");

    std::lock_guard<std::mutex> lock(g_user_mem_mutex);
    bool changed = false;
    bool removed_custom = false;

    auto remove_from_map = [&](std::unordered_map<std::string, std::vector<UserMemoryEntry>> &m,
                               const std::string &k_filter,
                               bool only_learned) {
        auto predicate = [&](const UserMemoryEntry &e) {
            if (e.word != target_word) return false;
            if (only_learned && e.frequency >= CUSTOM_PHRASE_BASE_FREQ) return false;
            if (e.frequency >= CUSTOM_PHRASE_BASE_FREQ) removed_custom = true;
            return true;
        };

        if (!k_filter.empty() && k_filter != "*") {
            auto it = m.find(k_filter);
            if (it != m.end()) {
                auto &list = it->second;
                auto old_sz = list.size();
                list.erase(std::remove_if(list.begin(), list.end(), predicate), list.end());
                if (list.size() != old_sz) changed = true;
                if (list.empty()) m.erase(it);
            }
        } else {
            for (auto it = m.begin(); it != m.end();) {
                auto &list = it->second;
                auto old_sz = list.size();
                list.erase(std::remove_if(list.begin(), list.end(), predicate), list.end());
                if (list.size() != old_sz) changed = true;
                if (list.empty()) it = m.erase(it);
                else ++it;
            }
        }
    };

    if (type_str == "S" || type_str == "s") {
        if (g_suppressed_words.erase(target_word) > 0) {
            changed = true;
            save_user_memory_locked();
        }
        return changed;
    }

    if (type_str == "P" || type_str == "p") {
        std::string clean_k = (target_key.empty() || target_key == "*") ? "*" : clean_pinyin_string(target_key.c_str());
        remove_from_map(g_user_pinyin_memory, clean_k, false);
        if (!removed_custom) {
            remove_from_map(g_user_pinyin_memory, "*", true);
            remove_from_map(g_user_memory, "*", true);
        }
    } else if (type_str == "C" || type_str == "c") {
        std::string clean_ctx = (target_key.empty() || target_key == "*") ? "*" : sanitize_context_key(target_key);
        remove_from_map(g_user_memory, clean_ctx.empty() ? target_key : clean_ctx, false);
        if (!removed_custom) {
            remove_from_map(g_user_pinyin_memory, "*", true);
            remove_from_map(g_user_memory, "*", true);
        }
    } else if (type_str == "*" || type_str.empty()) {
        std::string clean_k = (target_key.empty() || target_key == "*") ? "*" : clean_pinyin_string(target_key.c_str());
        remove_from_map(g_user_pinyin_memory, clean_k, false);
        remove_from_map(g_user_memory, target_key.empty() ? "*" : target_key, false);
    } else {
        std::string clean_k = clean_pinyin_string(type_str.c_str());
        if (!clean_k.empty()) {
            remove_from_map(g_user_pinyin_memory, clean_k, false);
        }
        if (!target_key.empty()) {
            remove_from_map(g_user_memory, sanitize_context_key(target_key), false);
        } else if (!removed_custom) {
            remove_from_map(g_user_memory, "*", true);
        }
    }

    if (suppress_bad_word) {
        remove_from_map(g_user_pinyin_memory, "*", false);
        remove_from_map(g_user_memory, "*", false);
        if (target_word.size() <= 2048 &&
            (g_suppressed_words.count(target_word) || g_suppressed_words.size() < MAX_MAP_KEYS)) {
            g_suppressed_words[target_word] = current_time_millis();
            changed = true;
        }
    }

    if (changed) {
        save_user_memory_locked();
    }
    return changed;
}

void rerank_candidates(
    const char *pinyin,
    const char *context,
    const char **candidates,
    const bool *is_user_learned,
    int count,
    int *out_indices
) {
    if (!candidates || count <= 0 || !out_indices) return;

    for (int i = 0; i < count; ++i) {
        out_indices[i] = i;
    }

    std::string ctx_str(context ? context : "");
    std::vector<std::string> tails = extract_context_tails(ctx_str, 8);

    std::vector<LmCandidateScore> scores(count);
    std::vector<bool> boosted(count, false);
    std::vector<bool> user_prioritized(count, false);
    std::vector<bool> is_suppressed(count, false);
    std::vector<int> user_max_freq(count, 0);

    for (int i = 0; i < count; ++i) {
        scores[i].original_index = i;
        scores[i].char_length = candidates[i] ? utf8_char_length(candidates[i]) : 0;
        scores[i].score = -static_cast<float>(i) * 0.4f;
    }

    bool has_boost = false;
    bool first_is_suppressed = false;
    std::string clean_py = clean_pinyin_string(pinyin);

    {
        std::lock_guard<std::mutex> lock(g_user_mem_mutex);
        int64_t now = current_time_millis();

        if (!g_suppressed_words.empty()) {
            for (int i = 0; i < count; ++i) {
                if (!candidates[i]) continue;
                if (g_suppressed_words.find(candidates[i]) != g_suppressed_words.end()) {
                    scores[i].score -= 25.0f;
                    is_suppressed[i] = true;
                    has_boost = true;
                    if (i == 0) first_is_suppressed = true;
                }
            }
        }

        if (!clean_py.empty()) {
            auto it = g_user_pinyin_memory.find(clean_py);
            if (it != g_user_pinyin_memory.end()) {
                for (int i = 0; i < count; ++i) {
                    if (!candidates[i] || is_suppressed[i]) continue;
                    std::string cand(candidates[i]);
                    for (const auto &entry : it->second) {
                        if (entry.word == cand) {
                            int64_t ts = (entry.last_used_timestamp > 0) ? entry.last_used_timestamp : now;
                            double days = std::max(0.0, static_cast<double>(now - ts) / (1000.0 * 86400.0));
                            float half_life = (entry.frequency >= CUSTOM_PHRASE_BASE_FREQ)
                                ? 1.0f
                                : std::pow(0.5f, static_cast<float>(days / 30.0));
                            float s = static_cast<float>(std::min(entry.frequency, 50)) * 20.0f * half_life;
                            scores[i].score += s;
                            has_boost = true;
                            boosted[i] = true;
                            user_prioritized[i] = true;
                            user_max_freq[i] = std::max(user_max_freq[i], entry.frequency);
                            break;
                        }
                    }
                }
            }
        }

        if (!tails.empty()) {
            for (int i = 0; i < count; ++i) {
                if (!candidates[i] || is_suppressed[i]) continue;
                std::string cand(candidates[i]);
                float best_user_score = 0.0f;
                int best_freq = 0;
                for (const auto &tail : tails) {
                    auto it = g_user_memory.find(tail);
                    if (it != g_user_memory.end()) {
                        for (const auto &entry : it->second) {
                            if (entry.word == cand) {
                                int64_t ts = (entry.last_used_timestamp > 0) ? entry.last_used_timestamp : now;
                                double days = std::max(0.0, static_cast<double>(now - ts) / (1000.0 * 86400.0));
                                float half_life_factor = (entry.frequency >= CUSTOM_PHRASE_BASE_FREQ)
                                    ? 1.0f
                                    : std::pow(0.5f, static_cast<float>(days / 30.0));
                                float s = static_cast<float>(std::min(entry.frequency, 50)) * 15.0f * half_life_factor;
                                if (s > best_user_score) {
                                    best_user_score = s;
                                    best_freq = entry.frequency;
                                }
                            }
                        }
                    }
                }
                if (best_user_score > 0.0f) {
                    scores[i].score += best_user_score;
                    has_boost = true;
                    boosted[i] = true;
                    user_prioritized[i] = true;
                    user_max_freq[i] = std::max(user_max_freq[i], best_freq);
                }
            }
        }
    }

    if (is_user_learned) {
        for (int i = 0; i < count; ++i) {
            if (is_user_learned[i] && !is_suppressed[i]) {
                scores[i].score += 15.0f;
                has_boost = true;
                boosted[i] = true;
                user_prioritized[i] = true;
                user_max_freq[i] = std::max(user_max_freq[i], 2);
            }
        }
    }

    std::vector<float> lm_scores(count, 0.0f);
    if (!tails.empty()) {
        std::unique_lock<std::mutex> lock(g_lm_mutex, std::defer_lock);
        if (!g_lm_is_embedded.load(std::memory_order_relaxed)) lock.lock();
        if (g_lm_loaded) {
            auto prep_tails = prepare_lm_tails(tails);
            if (!prep_tails.empty()) {
                for (int i = 0; i < count; ++i) {
                    if (candidates[i] && !is_suppressed[i]) {
                        float s = query_lm_ngram_prepared(prep_tails, candidates[i]);
                        if (s > 0.0f) {
                            lm_scores[i] = s;
                            scores[i].score += s;
                            has_boost = true;
                            boosted[i] = true;
                        }
                    }
                }
            }
        }
    }

    if (count > 0 && candidates[0] && scores[0].char_length >= 4 && !first_is_suppressed) {
        boosted[0] = true;
        has_boost = true;
    }

    float w_len = g_aggressive_long_phrase.load(std::memory_order_relaxed) ? 1.35f : 0.65f;
    for (int i = 0; i < count; ++i) {
        if (boosted[i] && candidates[i] && !is_suppressed[i]) {
            size_t l = scores[i].char_length;
            if (l > 2) {
                scores[i].score += static_cast<float>(l - 2) * w_len;
            }
        }
    }

    if (has_boost && count > 1) {
        int best_idx = 0;
        float max_score = scores[0].score;
        float orig_0_score = scores[0].score;

        for (int i = 1; i < count; ++i) {
            if (scores[i].score > max_score) {
                max_score = scores[i].score;
                best_idx = i;
            }
        }

        float flip_gate_delta = 1.20f;
        if (scores[0].char_length >= 2 && scores[best_idx].char_length == scores[0].char_length &&
            lm_scores[best_idx] == 0.0f && !user_prioritized[best_idx]) {
            flip_gate_delta = 2.20f;
        }

        bool is_user_chosen = (best_idx != 0 && user_prioritized[best_idx]);
        bool allow_short_override = (is_user_chosen && user_max_freq[best_idx] >= 2);

        bool is_short_truncation = false;
        if (!first_is_suppressed && !allow_short_override && best_idx != 0 &&
            scores[best_idx].char_length < scores[0].char_length) {
            if (scores[0].char_length >= 4 || (scores[0].char_length >= 2 && scores[best_idx].char_length == 1)) {
                is_short_truncation = true;
            }
        }

        auto cand_cmp = [&](const LmCandidateScore &a, const LmCandidateScore &b) {
            bool a_sup = is_suppressed[a.original_index];
            bool b_sup = is_suppressed[b.original_index];
            if (a_sup != b_sup) return !a_sup;
            return a.score > b.score;
        };

        if (!first_is_suppressed &&
            (is_short_truncation || (!is_user_chosen && best_idx != 0 && (max_score - orig_0_score) < flip_gate_delta))) {
            std::stable_sort(scores.begin() + 1, scores.end(), cand_cmp);
        } else {
            std::stable_sort(scores.begin(), scores.end(), cand_cmp);
        }

        for (int i = 0; i < count; ++i) {
            out_indices[i] = scores[i].original_index;
        }
    }
}

std::vector<std::string> predict_next_words(const char *context, int max_results) {
    std::vector<std::string> results;
    if (!context || max_results <= 0) return results;

    std::string ctx_str(context);
    std::vector<std::string> tails = extract_context_tails(ctx_str, 8);
    if (tails.empty()) return results;

    std::unordered_set<std::string> suppressed_snapshot;

    {
        std::lock_guard<std::mutex> lock(g_user_mem_mutex);
        for (const auto &kv : g_suppressed_words) {
            suppressed_snapshot.insert(kv.first);
        }
        int64_t now = current_time_millis();
        for (const auto &tail : tails) {
            auto it = g_user_memory.find(tail);
            if (it != g_user_memory.end()) {
                std::vector<std::pair<std::string, float>> ranked_user;
                ranked_user.reserve(it->second.size());
                for (const auto &entry : it->second) {
                    if (suppressed_snapshot.find(entry.word) != suppressed_snapshot.end()) continue;
                    if (ctx_str.size() >= entry.word.size() &&
                        ctx_str.compare(ctx_str.size() - entry.word.size(), entry.word.size(), entry.word) == 0) {
                        continue;
                    }
                    int64_t ts = (entry.last_used_timestamp > 0) ? entry.last_used_timestamp : now;
                    double days = std::max(0.0, static_cast<double>(now - ts) / (1000.0 * 86400.0));
                    float half_life = (entry.frequency >= CUSTOM_PHRASE_BASE_FREQ)
                        ? 1.0f
                        : std::pow(0.5f, static_cast<float>(days / 30.0));
                    ranked_user.push_back({entry.word, static_cast<float>(entry.frequency) * half_life});
                }
                std::sort(ranked_user.begin(), ranked_user.end(), [](const auto &a, const auto &b) {
                    return a.second > b.second;
                });
                for (const auto &item : ranked_user) {
                    if (std::find(results.begin(), results.end(), item.first) == results.end()) {
                        results.push_back(item.first);
                        if (static_cast<int>(results.size()) >= max_results) {
                            return results;
                        }
                    }
                }
            }
        }
    }

    {
        std::unique_lock<std::mutex> lock(g_lm_mutex, std::defer_lock);
        if (!g_lm_is_embedded.load(std::memory_order_relaxed)) lock.lock();
        if (g_lm_loaded) {
            std::string scratch_bytes;
            scratch_bytes.reserve(16);
            for (const auto &tail : tails) {
                std::string enc_tail = encode_octagram(tail);
                size_t node_pos = 0;
                size_t key_pos = 0;
                g_lm_trie.traverse(enc_tail.c_str(), node_pos, key_pos, enc_tail.length());

                if (key_pos == enc_tail.length()) {
                    std::vector<NextWordScore> cand_list;
                    int visited = 0;
                    scratch_bytes.clear();
                    dfs_next_words(g_lm_trie, node_pos, scratch_bytes, 0, 8, visited, 512, cand_list);

                    std::sort(cand_list.begin(), cand_list.end(), [](const NextWordScore &a, const NextWordScore &b) {
                        return a.value > b.value;
                    });

                    for (const auto &item : cand_list) {
                        if (item.word.size() >= 3 &&
                            suppressed_snapshot.find(item.word) == suppressed_snapshot.end() &&
                            std::find(results.begin(), results.end(), item.word) == results.end()) {
                            results.push_back(item.word);
                            if (static_cast<int>(results.size()) >= max_results) {
                                return results;
                            }
                        }
                    }
                }
            }
        }
    }

    return results;
}

void record_user_commit(const char *pinyin, const char *prev_context, const char *committed_text) {
    if (!committed_text) return;
    std::string word = trim_whitespace(committed_text);
    if (word.empty()) return;

    std::lock_guard<std::mutex> lock(g_user_mem_mutex);
    if (g_suppressed_words.find(word) != g_suppressed_words.end()) {
        return;
    }

    int64_t now = current_time_millis();
    bool is_custom_commit = false;

    std::string clean_py = clean_pinyin_string(pinyin);
    if (!clean_py.empty()) {
        auto it_py = g_user_pinyin_memory.find(clean_py);
        bool py_found = false;
        if (it_py != g_user_pinyin_memory.end()) {
            for (auto &entry : it_py->second) {
                if (entry.word == word) {
                    if (entry.frequency >= CUSTOM_PHRASE_BASE_FREQ) {
                        is_custom_commit = true;
                        entry.last_used_timestamp = now;
                    } else {
                        entry.frequency++;
                        entry.last_used_timestamp = now;
                    }
                    py_found = true;
                    break;
                }
            }
        }
        if (!py_found) {
            auto &py_list = g_user_pinyin_memory[clean_py];
            if (py_list.size() >= MAX_RECORD_BUCKET_ENTRIES) {
                auto min_it = std::min_element(py_list.begin(), py_list.end(), [](const UserMemoryEntry &a, const UserMemoryEntry &b) {
                    return a.frequency < b.frequency;
                });
                if (min_it != py_list.end() && min_it->frequency < CUSTOM_PHRASE_BASE_FREQ) {
                    *min_it = {word, 1, now};
                }
            } else {
                py_list.push_back({word, 1, now});
            }
        }
    }

    // 若本次上屏的是自定义快捷短语，不额外生成碎片的自学习语境记录
    if (!is_custom_commit && prev_context && std::strlen(prev_context) > 0) {
        std::string ctx_str(prev_context);
        std::vector<std::string> tails = extract_context_tails(ctx_str, 3);
        for (const auto &tail : tails) {
            auto it = g_user_memory.find(tail);
            if (it != g_user_memory.end()) {
                for (auto &entry : it->second) {
                    if (entry.word == word && entry.frequency >= CUSTOM_PHRASE_BASE_FREQ) {
                        entry.last_used_timestamp = now;
                        is_custom_commit = true;
                        break;
                    }
                }
            }
            if (is_custom_commit) break;
        }

        if (!is_custom_commit && !tails.empty()) {
            const std::string &primary_tail = tails.front();
            if (!primary_tail.empty() && primary_tail != "^" && primary_tail != word) {
                auto &list = g_user_memory[primary_tail];
                bool found = false;
                for (auto &entry : list) {
                    if (entry.word == word) {
                        if (entry.frequency < CUSTOM_PHRASE_BASE_FREQ) {
                            entry.frequency++;
                        }
                        entry.last_used_timestamp = now;
                        found = true;
                        break;
                    }
                }
                if (!found) {
                    if (list.size() >= MAX_RECORD_BUCKET_ENTRIES) {
                        auto min_it = std::min_element(list.begin(), list.end(), [](const UserMemoryEntry &a, const UserMemoryEntry &b) {
                            return a.frequency < b.frequency;
                        });
                        if (min_it != list.end() && min_it->frequency < CUSTOM_PHRASE_BASE_FREQ) {
                            *min_it = {word, 1, now};
                        }
                    } else {
                        list.push_back({word, 1, now});
                    }
                }
            }
        }
    }

    if (g_user_pinyin_memory.size() > MAX_MAP_KEYS) {
        for (auto it = g_user_pinyin_memory.begin(); it != g_user_pinyin_memory.end();) {
            if (it->second.empty() || (it->second.size() == 1 && it->second[0].frequency <= 1)) {
                it = g_user_pinyin_memory.erase(it);
            } else {
                ++it;
            }
        }
    }

    if (g_user_memory.size() > MAX_MAP_KEYS) {
        for (auto it = g_user_memory.begin(); it != g_user_memory.end();) {
            if (it->second.empty() || (it->second.size() == 1 && it->second[0].frequency <= 1)) {
                it = g_user_memory.erase(it);
            } else {
                ++it;
            }
        }
    }
}

void rollback_user_commit(const char *pinyin, const char *prev_context, const char *committed_text) {
    if (!committed_text) return;
    std::string word = trim_whitespace(committed_text);
    if (word.empty()) return;

    std::lock_guard<std::mutex> lock(g_user_mem_mutex);

    std::string clean_py = clean_pinyin_string(pinyin);
    if (!clean_py.empty()) {
        auto it = g_user_pinyin_memory.find(clean_py);
        if (it != g_user_pinyin_memory.end()) {
            auto &list = it->second;
            for (auto entry_it = list.begin(); entry_it != list.end();) {
                if (entry_it->word == word) {
                    if (entry_it->frequency < CUSTOM_PHRASE_BASE_FREQ) {
                        entry_it->frequency--;
                    }
                    if (entry_it->frequency <= 0) {
                        entry_it = list.erase(entry_it);
                    } else {
                        ++entry_it;
                    }
                    break;
                } else {
                    ++entry_it;
                }
            }
            if (list.empty()) {
                g_user_pinyin_memory.erase(it);
            }
        }
    }

    if (prev_context && std::strlen(prev_context) > 0) {
        std::string ctx_str(prev_context);
        std::vector<std::string> tails = extract_context_tails(ctx_str, 3);
        for (const auto &tail : tails) {
            if (tail.empty()) continue;
            auto it = g_user_memory.find(tail);
            if (it != g_user_memory.end()) {
                auto &list = it->second;
                for (auto entry_it = list.begin(); entry_it != list.end();) {
                    if (entry_it->word == word) {
                        if (entry_it->frequency < CUSTOM_PHRASE_BASE_FREQ) {
                            entry_it->frequency--;
                        }
                        if (entry_it->frequency <= 0) {
                            entry_it = list.erase(entry_it);
                        } else {
                            ++entry_it;
                        }
                        break;
                    } else {
                        ++entry_it;
                    }
                }
                if (list.empty()) {
                    g_user_memory.erase(it);
                }
            }
        }
    }
}

std::string truncate_sentence_context(const std::string &ctx) {
    if (ctx.empty()) return "";
    const char *p = ctx.data();
    const char *end = p + ctx.size();
    size_t last_boundary_end = std::string::npos;
    while (p < end) {
        uint32_t cp = next_utf8_codepoint(p, end);
        if (is_boundary_codepoint(cp)) {
            last_boundary_end = static_cast<size_t>(p - ctx.data());
        }
    }
    if (last_boundary_end == std::string::npos) return ctx;
    if (last_boundary_end >= ctx.size()) return "";
    return ctx.substr(last_boundary_end);
}

bool text_contains_chinese(const std::string &text) {
    const char *p = text.data();
    const char *end = p + text.size();
    while (p < end) {
        uint32_t cp = next_utf8_codepoint(p, end);
        if ((cp >= 0x4E00 && cp <= 0x9FFF) ||
            (cp >= 0x3400 && cp <= 0x4DBF) ||
            (cp >= 0x20000 && cp <= 0x2A6DF)) {
            return true;
        }
    }
    return false;
}

} // namespace xy
