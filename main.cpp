#include <filesystem>
#include <iostream>
#include <cstdint>
#include <algorithm>
#include <functional>
#include <vector>
#include <string>
#include <fstream>
#include <chrono>

#include "miniz.h"

#ifdef _WIN32
#include <windows.h>
#endif

namespace fs = std::filesystem;

using Searcher = std::boyer_moore_horspool_searcher<std::string::const_iterator>;

// ---------- поиск в буфере ----------
std::vector<std::size_t> findInBuffer(const std::vector<char>& buf,
                                       const std::string& sig) {
    std::vector<std::size_t> hits;
    if (buf.size() < sig.size()) return hits;

    Searcher searcher(sig.begin(), sig.end());
    auto begin = buf.begin();
    auto end = buf.end();
    auto it = begin;

    while (true) {
        it = std::search(it, end, searcher);
        if (it == end) break;
        hits.push_back(static_cast<std::size_t>(it - begin));
        ++it;
    }
    return hits;
}

// ---------- поиск в обычном файле (блоками с перекрытием) ----------
std::vector<std::size_t> scanFile(const fs::path& file, const std::string& sig) {
    constexpr std::size_t BLOCK = 64 * 1024;
    const std::size_t overlap = sig.size() - 1;

    std::ifstream in(file, std::ios::binary);
    if (!in) return {};

    std::vector<char> tail;
    std::vector<char> buffer;
    std::vector<std::size_t> hits;
    std::size_t offset = 0;

    while (true) {
        std::vector<char> block(BLOCK);
        in.read(block.data(), BLOCK);
        std::streamsize n = in.gcount();
        if (n <= 0) break;
        block.resize(static_cast<std::size_t>(n));

        buffer.clear();
        buffer.insert(buffer.end(), tail.begin(), tail.end());
        buffer.insert(buffer.end(), block.begin(), block.end());

        auto local = findInBuffer(buffer, sig);
        for (auto pos : local) {
            std::size_t abs = offset - tail.size() + pos;
            if (hits.empty() || hits.back() != abs)
                hits.push_back(abs);
        }

        offset += block.size();

        tail.clear();
        if (block.size() >= overlap)
            tail.assign(block.end() - overlap, block.end());
        else
            tail = block;
    }
    return hits;
}

// ---------- статистика ----------
struct Stats {
    std::size_t files = 0;
    std::size_t hits = 0;
};

// ---------- рекурсивный обход ZIP ----------
void scanZip(const fs::path& zipPath, const std::string& sig,
             Stats& stats, const std::string& prefix = "") {
    mz_zip_archive zip{};
    if (!mz_zip_reader_init_file(&zip, zipPath.string().c_str(), 0)) {
        std::cerr << "Cannot open archive: " << zipPath << '\n';
        return;
    }

    mz_uint n = mz_zip_reader_get_num_files(&zip);
    for (mz_uint i = 0; i < n; ++i) {
        if (mz_zip_reader_is_file_a_directory(&zip, i)) continue;

        mz_zip_archive_file_stat st;
        if (!mz_zip_reader_file_stat(&zip, i, &st)) continue;

        std::size_t size = 0;
        void* data = mz_zip_reader_extract_to_heap(&zip, i, &size, 0);
        if (!data) continue;

        ++stats.files;
        std::vector<char> buf(static_cast<char*>(data),
                              static_cast<char*>(data) + size);
        mz_free(data);

        auto hits = findInBuffer(buf, sig);
        for (auto off : hits) {
            std::cout << prefix << st.m_filename
                      << " : offset " << off << '\n';
            ++stats.hits;
        }

        // рекурсивная обработка вложенных архивов
        std::string name = st.m_filename;
        if (name.size() >= 4 &&
            name.substr(name.size() - 4) == ".zip") {
            fs::path tmp = fs::temp_directory_path() /
                           ("sigscan_nested_" + std::to_string(i) + ".zip");
            if (mz_zip_reader_extract_to_file(&zip, i,
                                              tmp.string().c_str(), 0)) {
                scanZip(tmp, sig, stats, prefix + name + "/");
                fs::remove(tmp);
            }
        }
    }
    mz_zip_reader_end(&zip);
}

// ---------- список записей архива ----------
void listArchive(const fs::path& zipPath) {
    mz_zip_archive zip{};
    if (!mz_zip_reader_init_file(&zip, zipPath.string().c_str(), 0)) {
        std::cerr << "Cannot open " << zipPath << '\n';
        return;
    }

    mz_uint n = mz_zip_reader_get_num_files(&zip);
    for (mz_uint i = 0; i < n; ++i) {
        mz_zip_archive_file_stat st;
        if (!mz_zip_reader_file_stat(&zip, i, &st)) continue;

        bool isDir = mz_zip_reader_is_file_a_directory(&zip, i);
        std::cout << (isDir ? "[DIR] " : "[FILE]")
                  << st.m_filename
                  << " (" << st.m_uncomp_size << " bytes)\n";
    }
    mz_zip_reader_end(&zip);
}

// ---------- main ----------
int main(int argc, char* argv[]) {
#ifdef _WIN32
    SetConsoleOutputCP(CP_UTF8);
#endif

    if (argc < 3) {
        std::cerr << "Usage: sigscan <directory_or_zip> <signature>\n";
        return 2;
    }

    fs::path target = argv[1];
    std::string sig = argv[2];

    if (!fs::exists(target)) {
        std::cerr << "Path not found: " << target << '\n';
        return 2;
    }

    auto t0 = std::chrono::steady_clock::now();
    Stats stats;

    if (fs::is_directory(target)) {
        for (const auto& e : fs::recursive_directory_iterator(
                 target, fs::directory_options::skip_permission_denied)) {
            if (!e.is_regular_file()) continue;

            ++stats.files;
            auto hits = scanFile(e.path(), sig);
            for (auto off : hits) {
                std::cout << fs::relative(e.path(), target)
                          << " : offset " << off << '\n';
                ++stats.hits;
            }
        }
    } else if (target.extension() == ".zip") {
        listArchive(target);
        scanZip(target, sig, stats);
    } else {
        std::cerr << "Unsupported target type: " << target << '\n';
        return 2;
    }

    auto t1 = std::chrono::steady_clock::now();
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count();

    std::cout << "\n--- Summary ---\n"
              << "Files scanned: " << stats.files << '\n'
              << "Hits found: " << stats.hits << '\n'
              << "Elapsed: " << ms << " ms\n";
    return 0;
}