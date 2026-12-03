module;
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

export module lyra.build;
import lyra.check;

export namespace lyra {
struct NativeBuildOptions { bool release{}, debugInfo{}, coverage{}, taskSnapshot{}; };
struct NativeBuildTimings { double codegenMs{}, linkMs{}; };
struct NativeArtifact { std::filesystem::path path; std::optional<std::string> digest; };
enum class NativePackageTool { Compiler, Archiver };
constexpr std::string_view nativePackageToolName(NativePackageTool tool) {
    return tool == NativePackageTool::Compiler ? "lyra-clang" : "llvm-ar";
}
std::optional<std::string> fileContentKey(const std::filesystem::path& file);
bool restoreCachedNative(const std::filesystem::path& cache, std::string_view key, const std::filesystem::path& output);
void storeCachedNative(const std::filesystem::path& cache, std::string_view key, const std::filesystem::path& output);
std::vector<NativeArtifact> build(const CheckedModule& functions, const std::vector<Source>& sources, const std::filesystem::path& output,
    NativeBuildOptions options, const std::vector<std::filesystem::path>& libraries, NativeBuildTimings* timings = nullptr);
struct NativeOutput { std::filesystem::path standard, error; };
struct TestDeadline { unsigned seconds; std::filesystem::path directory; };
int execute(const std::filesystem::path& executable, const std::vector<std::string_view>& arguments,
    const NativeOutput* output = nullptr, const TestDeadline* deadline = nullptr);
}
