// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_OPRETURN_NODE_H
#define BITCOIN_OPRETURN_NODE_H

#include <opreturn/options.h>

class ArgsManager;
struct NodeContext;

/**
 * How the node programs (ferrited, ferrite-qt and ferrite-qt-fext) keep the OP_RETURN index: its options, and the
 * chain client through which init registers the index's rpc calls (rpc/opreturn.h) and verifies, loads, starts,
 * flushes and stops it. src/init.cpp calls AddArgs from SetupServerArgs and Construct at the end of
 * AppInitInterfaces; nothing else of the node calls into the index.
 *
 * The programs differ in one flag, which ferrite-qt-fext sets with SetGuiHost before init: the GUI host shows the
 * index in its FEXT tab. There the index is on by default and its chain client is always made, so that the tab can
 * switch the index on while the program runs. In the other programs the index is off unless its option is set, and
 * while it is off Construct makes nothing at all: no object, no thread and no file, and it logs nothing unless one of
 * the index's other options is set (then one line says that the option is ignored).
 *
 * The code calls the index "the record" (Record, GetRecord, interfaces::OpReturnRecord); users read "the OP_RETURN
 * index" (RECORD_NOUN in opreturn/names.h).
 *
 * Threads: AddArgs, SetGuiHost and Construct run on the thread that initializes the node, before any thread of the
 * index exists.
 */
namespace opreturn {

/**
 * Registers the index's options with their help texts, and the second name of each, which works as the first and
 * which -help names only in the text of the first. Called once, from SetupServerArgs, before the arguments are
 * parsed. The help of -opreturnindex states the default of the program, so SetGuiHost must come first in the GUI
 * host.
 */
void AddArgs(ArgsManager& args);

/**
 * Called once, before init, by the program that shows the index in a GUI tab (ferrite-qt-fext): the index is then
 * kept by default, except with -disablewallet, the tab's stored choices count, and Construct makes the chain client
 * also while the index is off, so that the tab can switch it on. Tests may set it back.
 */
void SetGuiHost(bool gui_host = true);

/**
 * The facts of the node that the index's defaults depend on: -disablewallet from `args`, and the prune mode and
 * target as the node's base initialization has set them from -prune.
 */
NodeFacts ReadNodeFacts(const ArgsManager& args);

/**
 * Called by AppInitInterfaces, after the node's base initialization has set the prune mode and after the wallet's
 * chain client is made, so that the index's client comes after it.
 *
 * In a program that is not the GUI host it resolves the options from the arguments alone (ResolveOptions, with no
 * stored choices). While the index is off it makes nothing and returns true. While it is on it makes the index and
 * its chain client, appends the client to node.chain_clients, and GetRecord then returns the index. Should the index
 * fail later, the client sets the node's warning (GetWarnings), which points to getopreturninfo and which RPC
 * clients read and ferrite-qt shows on its Overview page and in its debug window. The node keeps one such warning: a
 * later one replaces it, and a fork warning hides it in the RPC fields.
 *
 * In the GUI host it always makes the index and its client, and resolves nothing yet: the GUI's extension resolves
 * the options with the tab's stored choices and hands them to the index (OpReturnRecord::setStartOptions) before init
 * calls verify(). If it does not, verify() resolves them from the arguments alone, with the GUI host's default. So
 * the options are resolved, and an ignored option logged, once in every program. The GUI shows a failure itself, so
 * the client sets no warning there.
 *
 * A value of an option that may not be set is reported by the client's verify(), which returns false after
 * InitError, so that start-up stops as for any bad option, whether or not the index is on; in a program that is not
 * the GUI host such a client holds no index.
 *
 * Init calls the client's registerRpcs(), verify(), load(), start(), flush() and stop() in that order (flush() and
 * stop() also after a start-up that failed), and lets go of it in Shutdown after stop(), outside cs_main. A client
 * that holds the index adds its rpc calls to the node's table at registerRpcs(), before the rpc server starts, so
 * they exist exactly while the index is kept, as the wallet's exist only with a wallet. stop() waits for the index's
 * worker, which may itself be waiting for cs_main, so it is never called under cs_main. Letting go of the client
 * neither stops the index nor waits for its worker. Until init has called load(), the index ignores a switch or a
 * rebuild that the tab asks for.
 *
 * Never throws, and takes no node lock. Returns false, after InitError, appending nothing, only when the client
 * could not be made (no arguments in `node`, or no memory).
 */
bool Construct(NodeContext& node);

} // namespace opreturn

#endif // BITCOIN_OPRETURN_NODE_H
