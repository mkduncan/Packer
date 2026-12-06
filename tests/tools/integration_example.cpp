// The engine-library example of docs/integration-guide.md. It is built and
// run as fast.Integration.EngineExampleRoundTrips, so the guide's code is
// compiled and exercised on every build.
#include "config/profile.hpp"
#include "engine/create.hpp"
#include "engine/extract.hpp"
#include "engine/report_json.hpp"
#include "engine/verify.hpp"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

namespace stdfs = std::filesystem;
using namespace packer;

static std::string read_all(const stdfs::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::ostringstream s;
    s << in.rdbuf();
    return s.str();
}

int main(int argc, char** argv) {
    if (argc != 2) {
        std::fprintf(stderr, "usage: packer_integration_example <work-dir>\n");
        return 2;
    }
    const stdfs::path work = argv[1];
    stdfs::remove_all(work);
    stdfs::create_directories(work / "input");
    std::ofstream(work / "input" / "hello.txt", std::ios::binary) << "Hello, archive.\n";

    // Create: the same job as `packer create example.pkra input --profile Balanced --deterministic`.
    engine::CreateOptions create;
    create.inputs = {work / "input"};
    create.output = work / "example.pkra";
    create.profile = *config::find_builtin("Balanced");
    create.deterministic = true;
    engine::Progress create_progress; // another thread may read it for live statistics
    const Result<engine::CreateReport> created = engine::create_archive(create, create_progress);
    if (!created) {
        std::fprintf(stderr, "create failed (%s): %s\n",
                     std::string(error_code_name(created.error().code)).c_str(),
                     created.error().message.c_str());
        return 1;
    }
    std::printf("%s\n", engine::create_report_json(*created, create.profile.name).c_str());

    // Verify: decode every block and check every digest, as `packer verify`.
    engine::Progress verify_progress;
    const Result<engine::VerifyReport> verified =
        engine::verify_archive(create.output, engine::VerifyOptions{}, verify_progress);
    if (!verified || !verified->ok()) {
        std::fprintf(stderr, "verify failed\n");
        return 1;
    }

    // Extract with the default safety policies (no overwriting, unsafe names
    // refused, links skipped), as `packer extract example.pkra --output out`.
    engine::ExtractOptions extract;
    extract.archive = create.output;
    extract.destination = work / "out";
    engine::Progress extract_progress;
    const Result<engine::ExtractReport> extracted = engine::extract_archive(extract, extract_progress);
    if (!extracted || !extracted->ok()) {
        std::fprintf(stderr, "extract failed\n");
        return 1;
    }
    if (read_all(work / "out" / "input" / "hello.txt") != "Hello, archive.\n") {
        std::fprintf(stderr, "restored content differs\n");
        return 1;
    }
    std::printf("round trip: %llu file(s) restored bit-exactly\n",
                static_cast<unsigned long long>(extracted->files));
    return 0;
}
