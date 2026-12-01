// Platform-native stand-in for lightning-doc-worker used by the Windows limit
// tests. It speaks the same length-prefixed frames and deliberately exceeds
// the configured budgets only when the guard did not constrain it.

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#if defined(_WIN32)
#include <io.h>
#include <windows.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace {

constexpr std::uint32_t kMaxHeaderBytes = 16 * 1024;
constexpr std::uint32_t kMaxPayloadBytes = 64 * 1024;
constexpr std::size_t kOverBudgetBytes = 320ull * 1024 * 1024;

bool readExact(void *buffer, std::size_t length)
{
    auto *bytes = static_cast<unsigned char *>(buffer);
    std::size_t filled = 0;
    while (filled < length) {
#if defined(_WIN32)
        const int count = ::_read(0, bytes + filled,
                                  static_cast<unsigned int>(length - filled));
#else
        const long count = ::read(STDIN_FILENO, bytes + filled, length - filled);
#endif
        if (count <= 0)
            return false;
        filled += std::size_t(count);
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
#if defined(_WIN32)
        const int count = ::_write(1, bytes + written,
                                   static_cast<unsigned int>(length - written));
#else
        const long count = ::write(STDOUT_FILENO, bytes + written, length - written);
#endif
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

std::string state(const char *value)
{
    return std::string("{\"v\":1,\"id\":0,\"generation\":0,\"kind\":\"state\",\"state\":\"")
        + value + "\"}";
}

void sleepMs(unsigned milliseconds)
{
#if defined(_WIN32)
    ::Sleep(milliseconds);
#else
    ::usleep(milliseconds * 1000);
#endif
}

} // namespace

int main(int argc, char **argv)
{
    const std::string mode = argc > 1 ? argv[1] : "echo";

    if (mode == "exit-start") {
        sleepMs(500);
        return 7;
    }

    std::vector<unsigned char> header;
    std::vector<unsigned char> payload;
    if (!readFrame(&header, &payload))
        return 2;
    if (!writeFrame(state("started")))
        return 2;

    if (mode == "memory") {
        if (!readFrame(&header, &payload))
            return 2;
#if defined(_WIN32)
        void *memory = ::VirtualAlloc(nullptr, kOverBudgetBytes,
                                      MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        if (!memory)
            return 3;
        volatile char *bytes = static_cast<volatile char *>(memory);
        for (std::size_t offset = 0; offset < kOverBudgetBytes; offset += 4096)
            bytes[offset] = 1;
#else
        void *memory = ::mmap(nullptr, kOverBudgetBytes, PROT_READ | PROT_WRITE,
                              MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (memory == MAP_FAILED)
            return 3;
        volatile char *bytes = static_cast<volatile char *>(memory);
        for (std::size_t offset = 0; offset < kOverBudgetBytes; offset += 4096)
            bytes[offset] = 1;
#endif
        if (!writeFrame(state("allocated")))
            return 3;
        sleepMs(10000);
        return 0;
    }

    if (mode == "cpu") {
        if (!readFrame(&header, &payload))
            return 2;
        volatile std::uint64_t counter = 0;
        for (;;)
            counter = counter + 1;
    }

    if (mode == "hang") {
        if (!readFrame(&header, &payload))
            return 2;
        for (;;)
            sleepMs(1000);
    }

    if (mode == "exit-after-start") {
        if (!readFrame(&header, &payload))
            return 2;
        return 9;
    }

    for (;;) {
        if (!readFrame(&header, &payload))
            return 0;
        if (!writeFrame(state("ok")))
            return 2;
    }
}
