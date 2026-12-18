// Copyright (c) 2018-2020 The Bitcoin Core developers
// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <opreturn/node.h>
#include <qt/bitcoin.h>
#include <qt/fext/fextextension.h>
#include <qt/fext/fextloader.h>
#include <qt/fext/fextworker.h>
#include <qt/guiextension.h>

#include <util/system.h>
#include <util/translation.h>
#include <util/url.h>

#include <QCoreApplication>
#include <QtGlobal>

#include <chrono>
#include <functional>
#include <string>

/** Translate string to current locale using Qt. */
extern const std::function<std::string(const char*)> G_TRANSLATION_FUN = [](const char* psz) {
    return QCoreApplication::translate("bitcoin-core", psz).toStdString();
};
UrlDecodeFn* const URL_DECODE = urlDecode;

/** What this program adds to the GUI of ferrite-qt. */
static FextExtension g_fext_extension;

int main(int argc, char* argv[])
{
    g_gui_extension = &g_fext_extension;
    // The program shows the OP_RETURN index in its FEXT tab: it is the index's GUI host, so that the index is kept by
    // default and its chain client is made also while it is off. Set before GuiMain registers the node's options,
    // so that -help states this program's default.
    opreturn::SetGuiHost();
    Q_INIT_RESOURCE(fext);
    const int result{GuiMain(argc, argv)};
    // The GUI has ended and the node has stopped. A loader or worker thread still in a read (once stopped it makes
    // nothing of what it reads) gets a second to end, so that it does not outlive this program's statics; then the
    // program ends anyway. The GUI never waits for them while it is live.
    const auto deadline{std::chrono::steady_clock::now() + std::chrono::seconds{1}};
    const auto left = [&] { return std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()); };
    FextLoader::WaitForThreads(left());
    FextWorker::WaitForThreads(left());
    return result;
}
