#include "lsp_server.h"

#include <iostream>
#include <string>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

int main(int argc, char** argv)
{
    if (argc != 2 || std::string(argv[1]) != "--stdio")
    {
        std::cerr << "Usage: AngelscriptLspWorker --stdio\n";
        return 1;
    }

#ifdef _WIN32
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
#endif

    return RunAngelScriptLsp(std::cin, std::cout);
}
