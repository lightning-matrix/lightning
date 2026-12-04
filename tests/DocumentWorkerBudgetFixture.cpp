// Platform-native stand-in for lightning-doc-worker used by the Linux limit
// tests. It speaks the same length-prefixed frames and deliberately exceeds
// the configured budgets only when the guard did not constrain it.

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include <cstdio>

#include <sys/mman.h>
#include <unistd.h>

namespace {

constexpr std::uint32_t kMaxHeaderBytes = 16 * 1024;
constexpr std::uint32_t kMaxPayloadBytes = 64 * 1024;
constexpr std::size_t kOverBudgetBytes = 320ull * 1024 * 1024;

bool readExact(void *buffer, std::size_t length)
{
    auto *bytes = static_cast<unsigned char *>(buffer);
    std::size_t filled = 0;
    while (filled < length) {
        const ssize_t read = ::read(STDIN_FILENO, bytes + filled, length - filled);
        if (read <= 0)
            return false;
        filled += std::size_t(read);
    }
    return true;
}

bool readU32(std::uint32_t *value)
{
    unsigned char bytes[4];
    if (!readExact(bytes, sizeof(bytes)))
        return false;
    *value = (std::uint32_t(bytes[0]) << 24) | (std::uint32_t(bytes[1]) << 16)
        | (std::uint32_t(bytes[2]) << 8) | std::uint32_t(bytes[3]);
    return true;
}

bool readFrame(std::vector<unsigned char> *header, std::vector<unsigned char> *payload)
{
    std::uint32_t headerLen = 0;
    if (!readU32(&headerLen) || headerLen > kMaxHeaderBytes)
        return false;
    header->resize(headerLen);
    if (headerLen > 0 && !readExact(header->data(), headerLen))
        return false;
    std::uint32_t payloadLen = 0;
    if (!readU32(&payloadLen) || payloadLen > kMaxPayloadBytes)
        return false;
    payload->resize(payloadLen);
    return payloadLen == 0 || readExact(payload->data(), payloadLen);
}

bool writeAll(const unsigned char *bytes, std::size_t length)
{
    std::size_t written = 0;
    while (written < length) {
        const ssize_t count = ::write(STDOUT_FILENO, bytes + written, length - written);
        if (count <= 0)
            return false;
        written += std::size_t(count);
    }
    return true;
}

bool writeFrame(const std::string &header)
{
    const std::uint32_t headerLen = std::uint32_t(header.size());
    unsigned char prefix[4] = {
        static_cast<unsigned char>((headerLen >> 24) & 0xff),
        static_cast<unsigned char>((headerLen >> 16) & 0xff),
        static_cast<unsigned char>((headerLen >> 8) & 0xff),
        static_cast<unsigned char>(headerLen & 0xff),
    };
    if (!writeAll(prefix, sizeof(prefix)))
        return false;
    if (!writeAll(reinterpret_cast<const unsigned char *>(header.data()), header.size()))
        return false;
    const unsigned char empty[4] = {0, 0, 0, 0};
    return writeAll(empty, sizeof(empty));
}

std::string state(const char *value, int version = 1)
{
    return std::string("{\"v\":")
        + std::to_string(version)
        + ",\"id\":0,\"generation\":0,\"kind\":\"state\",\"state\":\""
        + value + "\"}";
}

void recordFrame(const char *path, const std::vector<unsigned char> &header,
                 const std::vector<unsigned char> &payload)
{
    if (!path || !*path)
        return;
    if (FILE *file = std::fopen(path, "a")) {
        std::fprintf(file, "%zu %zu\n", header.size(), payload.size());
        std::fclose(file);
    }
}

} // namespace

int main(int argc, char **argv)
{
    const std::string mode = argc > 1 ? argv[1] : "echo";
    const char *recordPath = argc > 2 ? argv[2] : nullptr;

    if (mode == "exit-start") {
        ::usleep(500'000);
        return 7;
    }

    std::vector<unsigned char> header;
    std::vector<unsigned char> payload;
    if (!readFrame(&header, &payload))
        return 2;
    recordFrame(recordPath, header, payload);
    if (!writeFrame(mode == "mismatch" ? state("started", 2) : state("started")))
        return 2;

    if (mode == "memory") {
        if (!readFrame(&header, &payload))
            return 2;
        recordFrame(recordPath, header, payload);
        void *memory = ::mmap(nullptr, kOverBudgetBytes, PROT_READ | PROT_WRITE,
                              MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (memory == MAP_FAILED)
            return 3;
        volatile char *bytes = static_cast<volatile char *>(memory);
        for (std::size_t offset = 0; offset < kOverBudgetBytes; offset += 4096)
            bytes[offset] = 1;
        if (!writeFrame(state("allocated")))
            return 3;
        ::sleep(10);
        return 0;
    }

    if (mode == "cpu") {
        if (!readFrame(&header, &payload))
            return 2;
        recordFrame(recordPath, header, payload);
        volatile std::uint64_t counter = 0;
        for (;;)
            counter = counter + 1;
    }

    if (mode == "hang") {
        if (!readFrame(&header, &payload))
            return 2;
        recordFrame(recordPath, header, payload);
        for (;;)
            ::pause();
    }

    if (mode == "exit-after-start") {
        if (!readFrame(&header, &payload))
            return 2;
        recordFrame(recordPath, header, payload);
        return 9;
    }

    for (;;) {
        if (!readFrame(&header, &payload))
            return 0;
        recordFrame(recordPath, header, payload);
        if (!writeFrame(state("ok")))
            return 2;
    }
}
