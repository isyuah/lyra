#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <direct.h>
#define MAKE_DIRECTORY(path) _mkdir(path)
#else
#include <sys/stat.h>
#define MAKE_DIRECTORY(path) mkdir(path, 0700)
#endif

int main(int argc, char** argv) {
    if (argc != 7 || strcmp(argv[6], "argument with spaces and \"quotes\"")) return 2;
    if (getenv("LYRA_GENERATOR_TEST_VALUE")) return 3;
    FILE* outside = fopen(argv[5], "rb");
    if (outside) { fclose(outside); return 4; }
    FILE* input = fopen(argv[1], "rb");
    if (!input) return 5;
    char value[32];
    if (!fgets(value, sizeof(value), input) || fclose(input)) return 6;
    if (MAKE_DIRECTORY(argv[2])) return 7;
    char source[256];
    if (snprintf(source, sizeof(source), "%s/client.ly", argv[2]) >= (int)sizeof(source)) return 8;
    FILE* output = fopen(source, "wb");
    if (!output) return 9;
    fprintf(output, "pub fn generatedValue(): String { document }\nconst document: String = #embed(\"%s\")\n", argv[3]);
    if (fclose(output)) return 10;
    if (!strcmp(value, "fail")) { fputs("requested generator failure\n", stderr); return 11; }
    output = fopen(argv[3], "wb");
    if (!output) return 12;
    fputs(value, output);
    if (fclose(output)) return 13;
    output = fopen(argv[4], "wb");
    if (!output) return 14;
    fprintf(output, "{\"version\":1,\"mappings\":[{\"generated\":\"%s\",\"generatedLine\":1,\"input\":\"%s\",\"inputLine\":1,\"lineCount\":1}]}", source, argv[1]);
    return fclose(output) ? 15 : 0;
}
