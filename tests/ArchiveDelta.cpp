#include "netdisk-cpp/utils/Sha256.hpp"
#include "netdisk-cpp/utils/delta/BlockSignature.hpp"
#include "netdisk-cpp/utils/delta/DeltaPlan.hpp"
#include "netdisk-cpp/utils/delta/RollingChecksum.hpp"

#include <iostream>
#include <memory>
#include <random>

namespace
{
    using namespace netdisk::utils;
    void require(bool ok)
    {
        if (!ok)
            throw std::runtime_error("Delta test failed");
    }
    auto makeFile(const std::string& s)
    {
        auto file = std::unique_ptr<std::FILE, decltype(&std::fclose)>(std::tmpfile(), std::fclose);
        require(file && std::fwrite(s.data(), 1, s.size(), file.get()) == s.size());
        return file;
    }
} // namespace
int main()
{
    std::mt19937 random(12345);
    std::string old(32 * 65536 + 377, 0);
    for (auto& c : old)
        c = static_cast<char>(random());
    delta::RollingChecksum a, b;
    a.reset(std::string_view(old).substr(0, 65536));
    for (int i = 1; i < 128; ++i)
    {
        a.slide(old[i - 1], old[i + 65535]);
        b.reset(std::string_view(old).substr(i, 65536));
        require(a.value() == b.value());
    }
    auto run = [&](std::string s)
    {
        auto input = makeFile(old), source = makeFile(s);
        auto sig = delta::signatures(input.get(), old.size(), 0, {});
        auto plan = delta::match(source.get(), s.size(), old.size(), sig, {});
        require(plan.beneficial());
        auto wire = plan.encode();
        auto parsed = delta::decode(wire, old.size(), s.size());
        std::string out;
        for (auto& op : parsed.ops_)
            out.append(op.copy_ ? old : s, op.offset_, op.length_);
        Sha256 hash;
        hash.add(out);
        require(out == s && hash.digest() == parsed.digest_);
        wire.resize(wire.size() - 1);
        try
        {
            delta::decode(wire, old.size(), s.size());
            require(false);
        }
        catch (const std::invalid_argument&)
        {
        }
        return plan.literal_;
    };
    require(!run(old));
    require(run("x" + old) == 1);
    run(old + "tail");
    run(old.substr(65536) + old.substr(0, 65536));
    for (int i = 0; i < 30; ++i)
    {
        auto s = old;
        auto at = random() % s.size();
        s.replace(at, random() % 4096, 377, 'a');
        run(s);
    }
    // The first two windows deliberately have the same weak checksum.
    old.replace(0, 3, "aca");
    auto changed = old;
    changed.replace(0, 3, "bab");
    a.reset(std::string_view(old).substr(0, 65536));
    b.reset(std::string_view(changed).substr(0, 65536));
    require(a.value() == b.value());
    require(run(changed) == 65536);
    require(delta::blockSize(1ULL << 32) == 65536 && delta::blockSize((1ULL << 32) + 1) == 131072 &&
            delta::blockSize(1ULL << 36) == 1048576);
    std::stop_source cancel;
    cancel.request_stop();
    auto file = makeFile(old);
    bool cancelled = false;
    try
    {
        delta::signatures(file.get(), old.size(), 0, cancel.get_token());
    }
    catch (const std::runtime_error&)
    {
        cancelled = true;
    }
    require(cancelled);
    old.assign(old.size(), 0);
    require(!run(old));
    auto s = old;
    s.front() = 1;
    run(s);
    std::cout << "PASS rolling, shifts, edits, short tail, repeated blocks, reconstruction and "
                 "invalid wire\n";
}
