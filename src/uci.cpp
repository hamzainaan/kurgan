#include "uci.h"

#include "bench.h"
#include "datagen.h"
#include "evaluate.h"
#include "instant.h"
#include "movegen.h"
#include "nnue.h"
#include "perft.h"
#include "position.h"
#include "progressive.h"
#include "progressive_search.h"
#include "search.h"
#include "stats.h"
#include "version.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace
{
    bool debugMode = false;
    Move previousMove{};
    PieceType previousVictim = NO_PIECE_TYPE;

    std::string asciiLower(std::string text)
    {
        std::transform(text.begin(), text.end(), text.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return text;
    }

    // Parses the value of a UCI check option
    bool checkValue(const std::string &value)
    {
        const std::string lowered = asciiLower(value);
        return lowered == "true" || lowered == "1";
    }

    // Parses a whole token as an integer
    bool parseInteger(const std::string &token, int &value)
    {
        try
        {
            size_t used = 0;
            const int parsed = std::stoi(token, &used);
            if (used != token.size())
                return false;
            value = parsed;
            return true;
        }
        catch (const std::exception &)
        {
            return false;
        }
    }

    // Detects the tokens that end a searchmoves list
    bool isGoKeyword(const std::string &token)
    {
        static const char *const keywords[] = {"searchmoves", "ponder", "wtime", "btime", "winc",     "binc",
                                               "movestogo",   "depth",  "nodes", "mate",  "movetime", "infinite"};
        for (const char *keyword : keywords)
            if (token == keyword)
                return true;
        return false;
    }

    // Matches a UCI move string against the pseudo-legal move list.
    Move parseMove(const Position &pos, const std::string &s)
    {
        if (s.size() != 4 && s.size() != 5)
            return Move();

        const int fromFile = s[0] - 'a';
        const int fromRank = s[1] - '1';
        const int toFile = s[2] - 'a';
        const int toRank = s[3] - '1';

        if (fromFile < 0 || fromFile > 7 || fromRank < 0 || fromRank > 7 || toFile < 0 || toFile > 7 || toRank < 0
            || toRank > 7)
            return Move();

        const Square from = makeSquare(static_cast<File>(fromFile), static_cast<Rank>(fromRank));
        const Square to = makeSquare(static_cast<File>(toFile), static_cast<Rank>(toRank));

        PieceType promo = NO_PIECE_TYPE;
        if (s.size() == 5)
        {
            switch (static_cast<char>(std::tolower(static_cast<unsigned char>(s[4]))))
            {
            case 'n':
                promo = KNIGHT;
                break;
            case 'b':
                promo = BISHOP;
                break;
            case 'r':
                promo = ROOK;
                break;
            case 'q':
                promo = QUEEN;
                break;
            default:
                return Move();
            }
        }

        MoveList list;
        movegen::generatePseudoLegalMoves(pos, list);
        for (int i = 0; i < list.size; ++i)
        {
            const Move m = list.moves[i];
            if (m.from() != from)
                continue;

            if (!movegen::isLegal(pos, m))
                continue;

            if (m.isCastling())
            {
                if (promo != NO_PIECE_TYPE)
                    continue;
                if (movegen::chess960() ? m.to() == to : (to == castlingKingTo(m) || to == m.to()))
                    return m;
                continue;
            }

            if (m.to() != to)
                continue;
            if (m.isPromotion())
            {
                if (m.promoType() == promo)
                    return m;
            }
            else if (promo == NO_PIECE_TYPE)
            {
                return m;
            }
        }
        return Move();
    }

    Move parseVariantMove(const progressive::State &state, std::string text)
    {
        if (text.size() == 5)
            text[4] = static_cast<char>(std::tolower(static_cast<unsigned char>(text[4])));
        return progressive::parseMove(state, text);
    }

    bool readFen(std::istringstream &ss, std::string &fen, int optionalFields)
    {
        for (int i = 0; i < 4; ++i)
        {
            std::string part;
            if (!(ss >> part))
                return false;
            if (i > 0)
                fen += ' ';
            fen += part;
        }

        for (int i = 0; i < optionalFields; ++i)
        {
            ss >> std::ws;
            const int next = ss.peek();
            if (next == EOF || next < '0' || next > '9')
                break;
            std::string part;
            ss >> part;
            fen += ' ';
            fen += part;
        }
        return true;
    }

    // Applies a position command and keeps the old position on an invalid FEN
    void parsePosition(std::istringstream &ss, Position &pos)
    {
        std::string token;
        ss >> token;

        previousMove = Move();
        previousVictim = NO_PIECE_TYPE;

        if (token == "startpos")
        {
            pos.setFen(START_FEN);
        }
        else if (token == "fen")
        {
            std::string fen;
            if (!readFen(ss, fen, 2))
            {
                std::cout << "info string invalid fen '" << fen << '\'' << std::endl;
                return;
            }

            Position parsed = pos;
            if (!parsed.setFen(fen))
            {
                std::cout << "info string invalid fen '" << fen << '\'' << std::endl;
                return;
            }
            pos = parsed;
        }
        else
        {
            return;
        }

        ss >> token;
        if (token == "moves")
        {
            std::string moveStr;
            while (ss >> moveStr)
            {
                const Move m = parseMove(pos, moveStr);
                if (m.from() == m.to())
                {
                    std::cout << "info string invalid move '" << moveStr << '\'' << std::endl;
                    break;
                }
                const Piece victim = m.isEnPassant()  ? makePiece(static_cast<Color>(pos.sideToMove ^ 1), PAWN)
                                     : m.isCastling() ? NO_PIECE
                                                      : pos.board[m.to()];
                if (!pos.doMove(m))
                {
                    std::cout << "info string illegal move '" << moveStr << '\'' << std::endl;
                    break;
                }
                previousMove = m;
                previousVictim = victim == NO_PIECE ? NO_PIECE_TYPE : typeOf(victim);
            }
        }
    }

    void parseVariantPosition(std::istringstream &ss, progressive::State &state, progressive::History &history)
    {
        std::string token;
        ss >> token;

        previousMove = Move();
        previousVictim = NO_PIECE_TYPE;

        if (token == "startpos")
        {
            progressive::setFen(state, START_FEN);
        }
        else if (token == "fen")
        {
            std::string fen;
            if (!readFen(ss, fen, 3) || !progressive::setFen(state, fen))
            {
                std::cout << "info string invalid fen '" << fen << '\'' << std::endl;
                return;
            }
        }
        else
        {
            return;
        }

        history.clear();
        history.record(state);

        ss >> token;
        if (token == "moves")
        {
            std::string moveStr;
            while (ss >> moveStr)
            {
                const Move m = parseVariantMove(state, moveStr);
                if (m.from() == m.to())
                {
                    std::cout << "info string invalid move '" << moveStr << '\'' << std::endl;
                    break;
                }
                progressive::doMove(state, m);
                history.record(state);
            }
        }
    }

    // Parses go arguments into search limits
    template <typename MoveParser> search::SearchLimits parseGo(std::istringstream &ss, const MoveParser &toMove)
    {
        search::SearchLimits limits;
        std::vector<std::string> tokens;
        std::string token;
        while (ss >> token)
            tokens.push_back(token);

        int requestedSearchMoves = 0;
        for (size_t i = 0; i < tokens.size(); ++i)
        {
            const std::string &current = tokens[i];
            int value = 0;

            if (current == "ponder")
                limits.ponder = true;
            else if (current == "infinite")
                limits.infinite = true;
            else if (current == "searchmoves")
            {
                while (i + 1 < tokens.size() && !isGoKeyword(tokens[i + 1]))
                {
                    ++i;
                    ++requestedSearchMoves;
                    const Move m = toMove(tokens[i]);
                    if (m.from() == m.to())
                        std::cout << "info string invalid searchmoves '" << tokens[i] << '\'' << std::endl;
                    else
                        limits.searchmoves.push_back(m);
                }
            }
            else if (i + 1 < tokens.size() && parseInteger(tokens[i + 1], value))
            {
                if (current == "depth")
                    limits.depth = std::max(1, value);
                else if (current == "movetime")
                    limits.movetime = std::max(1, value);
                else if (current == "wtime")
                    limits.wtime = std::max(1, value);
                else if (current == "btime")
                    limits.btime = std::max(1, value);
                else if (current == "winc")
                    limits.winc = std::max(0, value);
                else if (current == "binc")
                    limits.binc = std::max(0, value);
                else if (current == "movestogo")
                    limits.movestogo = std::max(0, value);
                else if (current == "nodes")
                    limits.nodes = std::max(1, value);
                else if (current == "mate")
                    limits.mate = std::max(0, value);
                else
                    continue;

                ++i;
            }
        }

        if (requestedSearchMoves > 0 && limits.searchmoves.empty())
            std::cout << "info string no legal searchmoves, searching all moves" << std::endl;

        limits.previousMove = previousMove;
        limits.previousVictim = previousVictim;
        return limits;
    }

    // Runs searches in the background so the loop keeps reading commands
    class SearchThread
    {
    public:
        void start(const Position &pos, const search::SearchLimits &limits)
        {
            search::prepare(pos, limits);
            variant = false;
            active = true;
            thread = std::thread([pos, limits]() { search::go(pos, limits); });
        }

        void start(const progressive::State &state, const progressive::History &history,
                   const search::SearchLimits &limits)
        {
            progressive::prepare(state, limits, history);
            variant = true;
            active = true;
            thread = std::thread([state, limits]() { progressive::go(state, limits); });
        }

        void stop()
        {
            if (!active)
                return;
            if (variant)
                progressive::stop();
            else
                search::stop();
        }

        void ponderhit()
        {
            if (variant)
                progressive::ponderhit();
            else
                search::ponderhit();
        }

        void join()
        {
            if (active)
            {
                thread.join();
                active = false;
            }
        }

        bool running() const { return active && (variant ? progressive::isRunning() : search::isRunning()); }

    private:
        std::thread thread;
        bool active = false;
        bool variant = false;
    };

    // Answers the uci command with the engine id and options
    void printIdentity()
    {
        std::lock_guard<std::mutex> lock(search::outputLock());
        std::cout << "id name Kurgan " << KURGAN_VERSION << std::endl;
        std::cout << "id author Hamza Inan" << std::endl;
        std::cout << "option name Threads type spin default 1 min " << search::THREADS_MIN << " max "
                  << search::maxThreadCount() << std::endl;
        std::cout << "option name Hash type spin default 16 min " << search::HASH_MIN << " max " << search::HASH_MAX
                  << std::endl;
        std::cout << "option name Clear Hash type button" << std::endl;
        std::cout << "option name MultiPV type spin default 1 min " << search::MULTIPV_MIN << " max "
                  << search::MULTIPV_MAX << std::endl;
        std::cout << "option name Sharp Eye type check default false" << std::endl;
        std::cout << "option name Ponder type check default false" << std::endl;
        std::cout << "option name Contempt type spin default 0 min " << search::CONTEMPT_MIN << " max "
                  << search::CONTEMPT_MAX << std::endl;
        std::cout << "option name Move Overhead type spin default " << search::MOVE_OVERHEAD_DEFAULT << " min "
                  << search::MOVE_OVERHEAD_MIN << " max " << search::MOVE_OVERHEAD_MAX << std::endl;
        std::cout << "option name UCI_Chess960 type check default false" << std::endl;
        std::cout << "option name UCI_Variant type combo default chess var chess var progressive" << std::endl;
        std::cout << "option name UCI_AnalyseMode type check default false" << std::endl;
        std::cout << "option name UCI_ShowRefutations type check default false" << std::endl;
        std::cout << "option name UCI_Opponent type string default <empty>" << std::endl;
        std::cout << "option name Use NNUE type check default true" << std::endl;
        if constexpr (stats::ENABLED)
            std::cout << "option name Search Stats type check default false" << std::endl;
        std::cout << "option name Instant Moves type check default true" << std::endl;
        if (nnue::loaded())
            std::cout << "info string evaluation nnue (" << nnue::file() << ") id " << std::hex << nnue::hash()
                      << std::dec << std::endl;
        else
            std::cout << "info string evaluation " << evaluate::name() << " ("
                      << (nnue::supported() ? nnue::error() : "NNUE not compiled in") << ")" << std::endl;
        std::cout << "uciok" << std::endl;
    }

    // Splits a setoption command into its name and value
    void parseSetOption(std::istringstream &ss, std::string &name, std::string &value)
    {
        std::string token;
        bool inName = false;
        bool inValue = false;
        while (ss >> token)
        {
            if (token == "name")
            {
                inName = true;
                inValue = false;
            }
            else if (token == "value")
            {
                inName = false;
                inValue = true;
            }
            else if (inName)
            {
                if (!name.empty())
                    name += ' ';
                name += token;
            }
            else if (inValue)
            {
                if (!value.empty())
                    value += ' ';
                value += token;
            }
        }
    }

    // Applies a named option and reports unknown or invalid ones
    void applyOption(const std::string &name, const std::string &value)
    {
        const std::string key = asciiLower(name);

        try
        {
            if (key == "hash")
                search::setHashSize(std::stoi(value));
            else if (key == "threads")
                search::setThreads(std::stoi(value));
            else if (key == "ponder")
                return; // Pondering follows go ponder so the option keeps no state
            else if (key == "uci_chess960")
                movegen::setChess960(checkValue(value));
            else if (key == "uci_variant")
            {
                const std::string variant = asciiLower(value);
                if (variant == "chess" || variant == "progressive")
                    progressive::setEnabled(variant == "progressive");
                else
                    std::cout << "info string invalid value '" << value << "' for option " << name << std::endl;
            }
            else if (key == "multipv")
            {
                const int lines = std::stoi(value);
                search::setMultiPV(lines);
                progressive::setMultiPV(std::clamp(lines, search::MULTIPV_MIN, search::MULTIPV_MAX));
            }
            else if (key == "sharp eye")
                search::setSharpEye(checkValue(value));
            else if (key == "contempt")
                search::setContempt(std::stoi(value));
            else if (key == "uci_analysemode")
                search::setAnalyseMode(checkValue(value));
            else if (key == "uci_showrefutations")
                search::setShowRefutations(checkValue(value));
            else if (key == "uci_opponent")
                return; // The engine does not use opponent data
            else if (key == "move overhead")
            {
                const int ms = std::stoi(value);
                search::setMoveOverhead(ms);
                progressive::setMoveOverhead(std::clamp(ms, search::MOVE_OVERHEAD_MIN, search::MOVE_OVERHEAD_MAX));
            }
            else if (key == "clear hash")
            {
                search::clear();
                progressive::clear();
            }
            else if (key == "use nnue")
                nnue::setEnabled(checkValue(value));
            else if (key == "search stats")
                stats::setReporting(checkValue(value));
            else if (key == "instant moves")
                instant::setEnabled(checkValue(value));
            else if (!progressive::setTuningOption(name, std::stoi(value))
                     && !search::setTuningOption(name, std::stoi(value)))
                std::cout << "info string unknown option " << name << std::endl;
        }
        catch (const std::exception &)
        {
            std::cout << "info string invalid value '" << value << "' for option " << name << std::endl;
        }
    }

    // Runs the perft suite or divide or a plain node count
    void runPerft(std::istringstream &ss, Position &pos, const progressive::State &state)
    {
        std::string arg;
        ss >> arg;

        if (arg == "suite")
        {
            perft::suite();
            progressive::suite();
            progressive::mateSuite();
        }
        else if (arg == "divide")
        {
            int depth = 1;
            ss >> depth;
            if (progressive::enabled())
                progressive::divide(state, depth);
            else
                perft::divide(pos, depth);
        }
        else
        {
            int depth = 1;
            if (!arg.empty())
            {
                std::istringstream ds(arg);
                if (!(ds >> depth))
                    depth = 1;
            }

            const auto start = std::chrono::steady_clock::now();
            const uint64_t n = progressive::enabled() ? progressive::perft(state, depth) : perft::nodes(pos, depth);
            const long long ms =
                std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
            std::cout << "perft " << depth << " nodes " << n << " time " << ms << " ms";
            if (ms > 0)
                std::cout << " nps " << (n * 1000 / static_cast<uint64_t>(ms));
            std::cout << std::endl;
        }
    }

    // Prints the hand crafted and NNUE and final evaluations
    void printEval(const Position &pos)
    {
        std::cout << "eval " << evaluate::hce(pos) << std::endl;
        if (nnue::loaded())
            std::cout << "eval nnue " << nnue::evaluate(pos) << std::endl;
        std::cout << "eval final " << evaluate::evaluate(pos) << std::endl;
    }

    // Switches debug mode or prints the board when given no argument
    void handleDebug(std::istringstream &ss, const Position &pos, const progressive::State &state,
                     const progressive::History &history, bool searching)
    {
        std::string arg;
        ss >> arg;

        if (arg == "on")
        {
            if (!debugMode)
            {
                debugMode = true;
                std::lock_guard<std::mutex> lock(search::outputLock());
                std::cout << "info string debug on" << std::endl;
            }
        }
        else if (arg == "off")
        {
            debugMode = false;
        }
        else if (arg.empty() && !searching)
        {
            std::lock_guard<std::mutex> lock(search::outputLock());
            if (progressive::enabled())
            {
                progressive::printBoard(state, history);
            }
            else
            {
                pos.printBoard();
                std::cout << "Fen: " << pos.fen() << std::endl;
            }
        }
    }

    // Parses datagen arguments into options
    datagen::Options parseDatagenOptions(std::istringstream &ss)
    {
        datagen::Options options;
        std::string key;
        while (ss >> key)
        {
            if (key == "threads")
                ss >> options.workers;
            else if (key == "positions")
                ss >> options.positions;
            else if (key == "softnodes")
                ss >> options.softNodes;
            else if (key == "hardnodes")
                ss >> options.hardNodes;
            else if (key == "randomplies")
                ss >> options.randomPlies;
            else if (key == "hash")
                ss >> options.hash;
            else if (key == "seed")
                ss >> options.seed;
            else if (key == "out")
                ss >> options.out;
            else
                std::cout << "info string unknown datagen option " << key << std::endl;
        }
        return options;
    }
}

void uci::loop()
{
    search::init();
    progressive::init();

    nnue::loadEmbedded();

    Position pos;
    pos.setFen(START_FEN);

    progressive::State state;
    progressive::History history;
    progressive::setFen(state, START_FEN);
    history.record(state);

    SearchThread searcher;

    std::string line;
    while (std::getline(std::cin, line))
    {
        // Windows GUIs may deliver CRLF while another OS uses LF (or 0x0a0c).
        if (!line.empty() && line.back() == '\r')
            line.pop_back();

        std::istringstream ss(line);
        std::string cmd;
        ss >> cmd;

        if (debugMode && !cmd.empty())
        {
            std::lock_guard<std::mutex> lock(search::outputLock());
            std::cout << "info string " << line << std::endl;
        }

        if (cmd == "uci")
        {
            printIdentity();
        }
        else if (cmd == "isready")
        {
            std::lock_guard<std::mutex> lock(search::outputLock());
            std::cout << "readyok" << std::endl;
        }
        else if (cmd == "ucinewgame")
        {
            if (searcher.running())
                continue;
            searcher.join();
            search::clear();
            if (progressive::enabled())
                progressive::clear();
        }
        else if (cmd == "setoption")
        {
            // UCI only sends setoption while the engine is waiting.
            if (searcher.running())
                continue;

            std::string name;
            std::string value;
            parseSetOption(ss, name, value);
            searcher.join();
            const bool wasProgressive = progressive::enabled();
            applyOption(name, value);
            if (progressive::enabled() != wasProgressive)
            {
                pos.setFen(START_FEN);
                progressive::setFen(state, START_FEN);
                history.clear();
                history.record(state);
                previousMove = Move();
                previousVictim = NO_PIECE_TYPE;
            }
        }
        else if (cmd == "position")
        {
            if (searcher.running())
                continue;
            searcher.join();
            if (progressive::enabled())
                parseVariantPosition(ss, state, history);
            else
                parsePosition(ss, pos);
        }
        else if (cmd == "go")
        {
            if (searcher.running())
                continue;
            searcher.join();
            if (progressive::enabled())
                searcher.start(
                    state, history,
                    parseGo(ss, [&state](const std::string &text) { return parseVariantMove(state, text); }));
            else
                searcher.start(pos, parseGo(ss, [&pos](const std::string &text) { return parseMove(pos, text); }));
        }
        else if (cmd == "stop")
        {
            // stop outside a search is ignored.
            if (searcher.running())
                searcher.stop();
            searcher.join();
        }
        else if (cmd == "ponderhit")
        {
            if (searcher.running())
                searcher.ponderhit();
        }
        else if (cmd == "perft")
        {
            if (searcher.running())
                continue;
            searcher.join();
            runPerft(ss, pos, state);
        }
        else if (cmd == "eval")
        {
            if (searcher.running())
                continue;
            searcher.join();
            if (progressive::enabled())
                std::cout << "info string eval is not available in the progressive variant" << std::endl;
            else
                printEval(pos);
        }
        else if (cmd == "debug")
        {
            handleDebug(ss, pos, state, history, searcher.running());
        }
        else if (cmd == "bench")
        {
            if (searcher.running())
                continue;
            searcher.join();
            int depth = 0;
            ss >> depth;
            bench::run(depth);
        }
        else if (cmd == "datagen")
        {
            if (searcher.running())
                continue;
            searcher.join();
            datagen::run(parseDatagenOptions(ss));
        }
        else if (cmd == "quit")
        {
            if (searcher.running())
                searcher.stop();
            break;
        }
    }

    // End of input is equivalent to quit.
    searcher.stop();
    searcher.join();
}
