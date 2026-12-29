#!/usr/bin/env bash
#
# Copyright (c) 2026 The Ferrite Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
#
# Check that the node code of the OP_RETURN record (src/opreturn/) and the code of the FEXT GUI make none of the
# calls they must never make. The FEXT GUI shows text that anyone can write into an OP_RETURN output, so its code
# must never hand that text to anything that interprets it, act on it, or let it reach a place where Qt shows or
# logs text of its own choice. The checks, by number:
#
#   1   no rich text: QTextBrowser, QTextEdit (other than in a comment), setHtml(, appendHtml(, insertHtml(,
#       fromHtml(, toHtml(, setMarkdown(, Qt::RichText, Qt::AutoText, Qt::MarkdownText, and the properties html
#       and markdown of a form
#   2   in the forms: every QLabel has the text format Qt::PlainText, and no label opens or offers links
#       (openExternalLinks true, LinksAccessibleByMouse or LinksAccessibleByKeyboard)
#   3   no HTML: toHtmlEscaped, HtmlEscape, and the tags <b>, <br>, <span>, <p>, <hr>, <img> and <a>, in upper or
#       lower case, also as a form writes them (&lt;b&gt;)
#   4   opens nothing: QDesktopServices, openUrl, QUrl::fromUserInput, PaymentServer, receivedURI,
#       handleURIOrFile
#   5   runs no command and loads no code: system(, popen, QProcess, QJSEngine, QScriptEngine, QPluginLoader,
#       QLibrary
#   6   opens no connection: QNetworkAccessManager, QTcpSocket, QUdpSocket, QHostInfo, QDnsLookup,
#       QNetworkRequest
#   7   makes text of bytes only in src/qt/fext/displaytext.cpp: QString::fromUtf8(, QString::fromStdString(,
#       QString::fromLatin1(, fromLocal8Bit(, QTextCodec, and a QByteArray put into a QVariant
#   8   writes to the log only through its log file (src/opreturn/log.cpp, src/fext/log.cpp): no LogPrintf,
#       LogPrint, qDebug, qWarning, qInfo, qCritical, std::cout or std::cerr elsewhere
#   9   takes no wallet action: none of the wallet calls listed below, and no unlock( with an argument (a wallet
#       is unlocked with its passphrase; a lock's unlock() takes none)
#   10  uses no regular expressions and no thread pools: <regex>, std::regex, QRegExp, QRegularExpression,
#       QtConcurrent, QFuture, QThreadPool
#   11  builds and sends no transaction and includes no wallet or wallet GUI header: createTransaction,
#       BroadcastTransaction, and the headers listed below, also as the header or include of a form. The files of
#       the library qt/libfext_qt.a (listed below) are the ones that must include the plain GUI's headers that do
#       not compile under the strict string macros of the other FEXT Qt files; they are checked for the calls only.
#       One of them sends the messages that the user writes in the tab (src/qt/fext/fextwalletpublisher.cpp), and only
#       it may make the two calls; it takes the bytes of a message and nothing else (src/qt/fext/fextpublisher.h)
#   12  puts text into no tooltip, status tip, What's This, window title, message box detail, status bar
#       message or accessible name unless it is a translation, tr(...): setToolTip(, setStatusTip(,
#       setWhatsThis(, setWindowTitle(, setTabToolTip(, setInformativeText(, setDetailedText(, showMessage(,
#       setAccessibleName(, setAccessibleDescription(, QToolTip::showText(, QWhatsThis::showText(, and
#       setData( or setItemData( with the tooltip, status tip or What's This role; and shows no QMessageBox
#       outside src/qt/fext/displaytext.cpp. In src/qt/fext/ also no setText( (of a banner, a label, a button)
#       unless its argument starts with tr( or with a call of one of the shared texts of src/qt/fext/fexttexts.h
#       (each a translation, see that file), outside the banner's own files (fextbanner.cpp and fextbanner.h,
#       which declare and define its setText; fextbannerarea.cpp, which passes each banner the text that
#       DecideBanners chose from the translations of FextBanners in that file) and displaytext.cpp. It sees the
#       start of each call's argument only: a name filled into a translation with .arg( passes, and so does a text
#       given to a widget's constructor (new QLabel(text)), to setPlaceholderText( or to addAction(
#   13  translates only through tr(): no QObject::tr( or QCoreApplication::translate( outside
#       src/qt/fext/main.cpp, which copies the GUI's translation function; and every Q_OBJECT class is named
#       Fext...
#   14  no chained .arg( calls, which would substitute a placeholder inside a substituted name again
#   15  no functor form of QMetaObject::invokeMethod (a second argument that starts with [ or &), which the Qt of
#       the release builds lacks
#   16  includes no header of a wallet or of a way to send transactions: none under wallet/, nor interfaces/wallet.h,
#       node/transaction.h or rpc/rawtransaction_util.h; so nothing of the record can act on a wallet or read one
#   17  calls no switch of the record and takes no file or command from a caller: none of setRecordEnabled,
#       setMempoolEnabled, setMaxSize, requestRebuild, markOwn and setStartOptions, and no fopen, CAutoFile, fs::,
#       system( or popen
#   18  repeats nothing a caller sent: none of the tree's argument helpers that put the argument into their error
#       (ParseHashV, ParseHashO, ParseHexV, ParseHexO, RPCTypeCheck, RPCTypeCheckObj, RPCTypeCheckArgument) or into
#       UniValue's (get_int, get_int64, get_real), and every JSONRPCError( takes the code and the message of the one
#       table of messages (JSONRPCError(text.code, text.message), with any names), never a text made in place; and
#       every throw throws such an error, since the rpc server sends any other exception's own text to the caller
#       (std::runtime_error("..." + order) would repeat what was sent)
#   19  no class of a feature that the Qt of the release builds is configured without (depends/packages/qt.mk,
#       its -no-feature-... options): QTextBrowser, QColorDialog, QFontComboBox, QKeySequenceEdit, QLCDNumber,
#       QDial, QWizard, QUndoStack and the other undo classes, QSyntaxHighlighter, the printing classes,
#       QStateMachine and the other state machine classes (QState, QFinalState, QHistoryState, the transitions),
#       QCommandLineParser, QUdpSocket, the SQL classes, QTextDocumentWriter, QPdfWriter, QSessionManager,
#       QNetworkProxy, QNetworkProxyFactory, QNetworkProxyQuery, QNetworkDiskCache, QNetworkConfigurationManager,
#       QNetworkConfiguration, QNetworkSession, and the classes of Qt XML (QDomDocument, QDomElement, QDomNode,
#       QXmlSimpleReader). Classes newer than Qt 5.9 are not looked for here: CI's build against the release Qt
#       fails on them
#
# The record's node code is checked by 5, 8, 9, 10, 11 and 16, which apply to code without a user interface; its
# rpc calls (src/rpc/opreturn.h and .cpp), which read the record for clients, by those and by 17 and 18; the
# record's interface (src/interfaces/opreturn.h) by 16; the FEXT GUI's code by checks 1 to 15 and 19. Its files are
# those of src/fext/ (the code without Qt), of src/qt/fext/ (the tab) and its forms, src/qt/forms/fext*.ui, which
# every check reads and check 2 reads as forms. The FEXT tests (src/test/fext_*, src/qt/test/fext*) must do some of
# what the GUI must not, to test it: catch the URLs the tab would open, run the program, make the wallet's
# transactions the tab is tested beside; they are checked by 10, 15 and 19, which keep them building on the Qt of
# the release builds and free of regular expressions.
#
# The checks read statements, not lines: the lines of a statement written over several lines are joined into one,
# so that a call is found however it is laid out, and a finding names the statement's first line. A line that is
# blank, starts with #, < or * (a preprocessor line, a line of a form, a line of a comment) or holds a comment
# (//, /* or */) stands alone; the other lines are joined up to one that ends with ;, { or }.
#
# Each check first runs on its sample in test/lint/fext-safety-samples/, and must find every statement of it but
# the first line, which says what the sample is, so that a check that can no longer find a call fails too; no
# check may find anything in good.txt there. The checks read comments too (but for QTextEdit): a comment that
# names a call they look for fails as the call would.

export LC_ALL=C

cd "$(dirname "$0")/../.." || exit 1

SAMPLES=test/lint/fext-safety-samples
WORD_START='(^|[^A-Za-z0-9_])'
WORD_END='([^A-Za-z0-9_]|$)'

CHECK_1="${WORD_START}(QTextBrowser|Qt::RichText|Qt::AutoText|Qt::MarkdownText)${WORD_END}|${WORD_START}(setHtml|appendHtml|insertHtml|fromHtml|toHtml|setMarkdown)[[:space:]]*\\(|<property name=\"(html|markdown)\""
CHECK_1_EDIT="${WORD_START}QTextEdit${WORD_END}"
# Tag names in either case; a form writes < and > as &lt; and &gt;.
HTML_TAGS='[bB]|[bB][rR]|[sS][pP][aA][nN]|[pP]|[hH][rR]|[iI][mM][gG]|[aA]'
CHECK_3="${WORD_START}(toHtmlEscaped|HtmlEscape)${WORD_END}|(<|&lt;)(${HTML_TAGS})([[:space:]/>]|&gt;|$)"
CHECK_4="${WORD_START}(QDesktopServices|openUrl|PaymentServer|receivedURI|handleURIOrFile)${WORD_END}|QUrl::fromUserInput"
CHECK_5="${WORD_START}(system|popen)[[:space:]]*\\(|${WORD_START}(QProcess|QJSEngine|QScriptEngine|QPluginLoader|QLibrary)${WORD_END}"
CHECK_6="${WORD_START}(QNetworkAccessManager|QTcpSocket|QUdpSocket|QHostInfo|QDnsLookup|QNetworkRequest)${WORD_END}"
CHECK_7="QString::(fromUtf8|fromStdString|fromLatin1)[[:space:]]*\\(|${WORD_START}fromLocal8Bit[[:space:]]*\\(|${WORD_START}QTextCodec${WORD_END}|QVariant[[:space:]]*(\\(|\\{)[[:space:]]*QByteArray|fromValue[[:space:]]*(<[[:space:]]*QByteArray[[:space:]]*>)?[[:space:]]*\\([[:space:]]*QByteArray"
CHECK_8="${WORD_START}(LogPrintf|LogPrint|qDebug|qWarning|qInfo|qCritical)${WORD_END}|std::(cout|cerr)${WORD_END}"
WALLET_CALLS="sendCoins|commitTransaction|lockCoin|unlockCoin|setAddressBook|delAddressBook|signMessage|encryptWallet|changeWalletPassphrase|backupWallet|abandonTransaction|createBumpTransaction|signBumpTransaction|commitBumpTransaction|rebroadcastTransaction|getNewDestination|reserveNewDestination|fillPSBT|addDestData|eraseDestData|executeRpc|RPCConsole|setAddress|pasteEntry|handleURIOrFile|receivedURI|setWalletLocked"
CHECK_9="${WORD_START}(${WALLET_CALLS})${WORD_END}|${WORD_START}unlock[[:space:]]*\\([[:space:]]*[^)[:space:]]"
CHECK_10="#[[:space:]]*include[[:space:]]*<regex>|std::regex|${WORD_START}(QRegExp|QRegularExpression|QtConcurrent|QFuture|QThreadPool)${WORD_END}"
WALLET_HEADERS='interfaces/wallet\.h|wallet/wallet\.h|wallet/coincontrol\.h|node/transaction\.h|qt/walletmodeltransaction\.h|qt/walletmodel\.h|qt/transactiontablemodel\.h|qt/bitcoingui\.h|qt/sendcoinsdialog\.h|qt/walletframe\.h|qt/bitcoinunits\.h'
CHECK_11_CALLS="${WORD_START}(createTransaction|BroadcastTransaction)${WORD_END}"
CHECK_11="${CHECK_11_CALLS}|#[[:space:]]*include[[:space:]]*[<\"](${WALLET_HEADERS})[>\"]|<(header|include)([[:space:]][^>]*)?>(${WALLET_HEADERS})<"
TEXT_SETTERS='setToolTip|setStatusTip|setWhatsThis|setWindowTitle|setInformativeText|setDetailedText|showMessage|setAccessibleName|setAccessibleDescription'
CHECK_12_SET="${WORD_START}(${TEXT_SETTERS})[[:space:]]*\\("
CHECK_12_TR="${WORD_START}(${TEXT_SETTERS})[[:space:]]*\\([[:space:]]*tr[[:space:]]*\\("
CHECK_12_TAB="${WORD_START}setTabToolTip[[:space:]]*\\("
CHECK_12_TAB_TR="${WORD_START}setTabToolTip[[:space:]]*\\([^,]*,[[:space:]]*tr[[:space:]]*\\("
CHECK_12_SHOW="(QToolTip|QWhatsThis)::showText[[:space:]]*\\(|${WORD_START}(setData|setItemData)[[:space:]]*\\(.*Qt::(ToolTipRole|StatusTipRole|WhatsThisRole)"
CHECK_12_BOX="${WORD_START}QMessageBox${WORD_END}"
CHECK_12_TEXT="${WORD_START}setText[[:space:]]*\\("
# The functions of src/qt/fext/fexttexts.h: each returns a translation of a constant text, with numbers or an option
# of the command line filled in, and never a string from the chain. Named one by one: displaytext.h's functions
# (TxidText, AddressText) also end in "Text" and turn chain data into text.
SHARED_TEXTS='GapText|NumberText|BlocksText|SizeText|DateText|StateText|ExplicitOptionNote'
CHECK_12_TEXT_TR="${WORD_START}setText[[:space:]]*\\([[:space:]]*(tr|fext::(${SHARED_TEXTS}))[[:space:]]*\\("
CHECK_13="(QObject::tr|QCoreApplication::translate)[[:space:]]*\\("
# The first argument may hold parentheses one level deep, as in .arg(QString::number(n)).arg(b).
CHECK_14="\\.arg[[:space:]]*\\(([^()]|\\([^()]*\\))*\\)[[:space:]]*\\.arg[[:space:]]*\\("
CHECK_15="invokeMethod[[:space:]]*\\([^,]*,[[:space:]]*[[&]"
CHECK_16="#[[:space:]]*include[[:space:]]*[<\"](wallet/[^>\"]*|interfaces/wallet\\.h|node/transaction\\.h|rpc/rawtransaction_util\\.h)[>\"]"
CHECK_17="${WORD_START}(setRecordEnabled|setMempoolEnabled|setMaxSize|requestRebuild|markOwn|setStartOptions|fopen|CAutoFile)${WORD_END}|${WORD_START}fs::|${WORD_START}(system|popen)[[:space:]]*\\("
CHECK_18="${WORD_START}(ParseHashV|ParseHashO|ParseHexV|ParseHexO|RPCTypeCheck|RPCTypeCheckObj|RPCTypeCheckArgument|get_int|get_int64|get_real)${WORD_END}"
CHECK_18_ERROR="${WORD_START}JSONRPCError[[:space:]]*\\("
# The one form a JSONRPCError( call may take: the code and the message of an entry of the table of messages.
CHECK_18_TABLE="${WORD_START}JSONRPCError[[:space:]]*\\([[:space:]]*[A-Za-z_][A-Za-z0-9_]*\\.code[[:space:]]*,[[:space:]]*[A-Za-z_][A-Za-z0-9_]*\\.message[[:space:]]*\\)"
CHECK_18_THROW="${WORD_START}throw${WORD_END}"
# The one form a throw may take: an error of the table of messages, in the form above.
CHECK_18_THROW_TABLE="${WORD_START}throw[[:space:]]+JSONRPCError[[:space:]]*\\([[:space:]]*[A-Za-z_][A-Za-z0-9_]*\\.code[[:space:]]*,[[:space:]]*[A-Za-z_][A-Za-z0-9_]*\\.message[[:space:]]*\\)"
RELEASE_QT_MISSING='QTextBrowser|QColorDialog|QFontComboBox|QKeySequenceEdit|QLCDNumber|QDial|QWizard|QWizardPage|QUndoStack|QUndoCommand|QUndoGroup|QUndoView|QSyntaxHighlighter|QPrinter|QPrintDialog|QPrintPreviewDialog|QPrintPreviewWidget|QPageSetupDialog|QStateMachine|QState|QFinalState|QHistoryState|QSignalTransition|QEventTransition|QKeyEventTransition|QMouseEventTransition|QAbstractState|QAbstractTransition|QCommandLineParser|QCommandLineOption|QUdpSocket|QSqlDatabase|QSqlQuery|QTextDocumentWriter|QPdfWriter|QSessionManager|QNetworkProxy|QNetworkProxyFactory|QNetworkProxyQuery|QNetworkDiskCache|QNetworkConfigurationManager|QNetworkConfiguration|QNetworkSession|QDomDocument|QDomElement|QDomNode|QXmlSimpleReader'
CHECK_19="${WORD_START}(${RELEASE_QT_MISSING})${WORD_END}"

# statements <file>...: the statements of the files, as "file:line:text", line being the statement's first line.
statements() {
    awk '
        function flush() { if (n) print file ":" first ":" text; n = 0 }
        FNR == 1 { flush() }
        /^[ \t]*[#<*]/ || /^[ \t]*$/ || index($0, "//") || index($0, "/*") || index($0, "*/") {
            flush()
            print FILENAME ":" FNR ":" $0
            next
        }
        { if (n++) text = text " " $0; else { file = FILENAME; first = FNR; text = $0 } }
        /[;{}][ \t]*$/ { flush() }
        END { flush() }' "$@"
}

# grep_lines <pattern> <file>...: the statements of the files that match, as "file:line:text".
grep_lines() {
    local pattern=$1
    shift
    [ $# -eq 0 ] && return
    # The pattern may match from the colon before the text on, which is a word's start.
    statements "$@" | grep -E -- "^[^:]*:[0-9]+.*(${pattern})"
}

# The statements of grep_lines output whose text, once a // comment is cut off and unless it is a line of a block
# comment, still matches the pattern.
outside_comments() {
    local pattern=$1 line text
    while IFS= read -r line; do
        text=${line#*:}
        text=${text#*:}
        text=${text%%//*}
        grep -q -E '^[[:space:]]*(\*|/\*)' <<< "${text}" && continue
        grep -q -E -- "${pattern}" <<< "${text}" && echo "${line}"
    done
}

# find_<number> <file>...: the lines of the files that break the check.
find_1() { grep_lines "${CHECK_1}" "$@"; grep_lines "${CHECK_1_EDIT}" "$@" | outside_comments "${CHECK_1_EDIT}"; }
find_2() {
    [ $# -eq 0 ] && return
    grep -n -E 'openExternalLinks|LinksAccessibleBy' "$@" /dev/null | grep -v -E 'openExternalLinks.*<bool>false</bool>'
    grep -n -A3 -E '<property name="openExternalLinks">' "$@" /dev/null | grep -E '<bool>true</bool>'
    # Each QLabel needs a textFormat property of Qt::PlainText before its widget ends.
    awk '
        /<widget class="QLabel"/ { label = 1; plain = 0; start = FNR; next }
        label && /<property name="textFormat">/ { format = 1; next }
        label && format && /<enum>/ { plain = ($0 ~ /<enum>Qt::PlainText<\/enum>/); format = 0; next }
        label && /<\/widget>/ {
            if (!plain) print FILENAME ":" start ": a QLabel without the text format Qt::PlainText"
            label = 0
        }' "$@"
}
find_3() { grep_lines "${CHECK_3}" "$@"; }
find_4() { grep_lines "${CHECK_4}" "$@"; }
find_5() { grep_lines "${CHECK_5}" "$@"; }
find_6() { grep_lines "${CHECK_6}" "$@"; }
find_7() { grep_lines "${CHECK_7}" "$@"; }
find_8() { grep_lines "${CHECK_8}" "$@"; }
find_9() { grep_lines "${CHECK_9}" "$@"; }
find_10() { grep_lines "${CHECK_10}" "$@"; }
find_11() { grep_lines "${CHECK_11}" "$@"; }
find_11_calls() { grep_lines "${CHECK_11_CALLS}" "$@"; }
find_12() {
    grep_lines "${CHECK_12_SET}" "$@" | grep -v -E -- "${CHECK_12_TR}"
    grep_lines "${CHECK_12_TAB}" "$@" | grep -v -E -- "${CHECK_12_TAB_TR}"
    grep_lines "${CHECK_12_SHOW}" "$@" | grep -v -E -- "${WORD_START}tr[[:space:]]*\\("
}
find_12_box() { grep_lines "${CHECK_12_BOX}" "$@"; }
# Each setText( call is judged on its own, by the start of its argument (cut from the statement with the name or
# call that begins it): a statement that holds a translated call and another call is found for the other.
find_12_text() {
    local line call
    local start="${WORD_START}setText[[:space:]]*\\([[:space:]]*[A-Za-z0-9_:]*[[:space:]]*\\(?"
    grep_lines "${CHECK_12_TEXT}" "$@" | while IFS= read -r line; do
        while IFS= read -r call; do
            if ! grep -q -E -- "${CHECK_12_TEXT_TR}" <<< "${call}"; then
                echo "${line}"
                break
            fi
        done < <(grep -o -E -- "${start}" <<< "${line#*:*:}")
    done
}
find_13() {
    grep_lines "${CHECK_13}" "$@"
    [ $# -eq 0 ] && return
    # The class that a Q_OBJECT line belongs to is the last one declared above it.
    awk '
        FNR == 1 { name = "" }
        match($0, /^[ \t]*class[ \t]+[A-Za-z_][A-Za-z0-9_]*/) { name = substr($0, RSTART, RLENGTH); sub(/^[ \t]*class[ \t]+/, "", name) }
        /Q_OBJECT/ && name !~ /^Fext/ { print FILENAME ":" FNR ": a Q_OBJECT class named " name }' "$@"
}
find_14() { grep_lines "${CHECK_14}" "$@"; }
find_15() { grep_lines "${CHECK_15}" "$@"; }
find_16() { grep_lines "${CHECK_16}" "$@"; }
find_17() { grep_lines "${CHECK_17}" "$@"; }
find_18() {
    grep_lines "${CHECK_18}" "$@"
    grep_lines "${CHECK_18_ERROR}" "$@" | grep -v -E -- "${CHECK_18_TABLE}"
    grep_lines "${CHECK_18_THROW}" "$@" | outside_comments "${CHECK_18_THROW}" | grep -v -E -- "${CHECK_18_THROW_TABLE}"
}
find_19() { grep_lines "${CHECK_19}" "$@"; }

EXIT_CODE=0

# check_sample <finder> <number> <description>: the finder must report every statement of the sample but its first
# line.
check_sample() {
    local finder=$1 number=$2 description=$3 sample="${SAMPLES}/check$2.txt" found expected line
    if [ ! -f "${sample}" ]; then
        echo "Check ${number} (${description}) has no sample ${sample}."
        EXIT_CODE=1
        return
    fi
    found=$(${finder} "${sample}" | cut -d: -f2 | sort -u)
    if [ "${number}" = 2 ]; then
        # A form: the check must find something in it.
        expected=$([ -n "${found}" ] && echo "${found}")
    else
        expected=$(statements "${sample}" | awk -F: '$2 > 1 && $0 !~ /^[^:]*:[0-9]+:[ \t]*$/ { print $2 }' | sort -u)
    fi
    if [ -z "${found}" ] || [ "${found}" != "${expected}" ]; then
        echo "Check ${number} (${description}) does not find everything it looks for in ${sample}; it finds lines: ${found//$'\n'/ }"
        EXIT_CODE=1
    fi
}

# run_check <finder> <number> <what the code must not do> <name of the code> <files, one per line> [<file that may break it>...]
run_check() {
    local finder=$1 number=$2 description=$3 code=$4 files=$5 output allowed
    shift 5
    for allowed in "$@"; do
        files=$(grep -v -x -F -- "${allowed}" <<< "${files}")
    done
    [ -z "${files}" ] && return
    # shellcheck disable=SC2086
    output=$(${finder} ${files})
    if [ -n "${output}" ]; then
        echo "Check ${number}: ${code} must not ${description}:"
        echo "${output}"
        echo
        EXIT_CODE=1
    fi
}

RECORD_FILES=$(git ls-files -- 'src/opreturn/*')
FEXT_FILES=$(git ls-files -- 'src/fext/*' 'src/qt/fext/*' 'src/qt/forms/fext*.ui')
FEXT_QT_FILES=$(git ls-files -- 'src/qt/fext/*')
# The files of qt/libfext_qt.a (src/Makefile.qt.include, BITCOIN_QT_FEXT_H and BITCOIN_QT_FEXT_CPP).
LIBFEXT_QT_FILES="src/qt/fext/fextextension.cpp src/qt/fext/fextextension.h src/qt/fext/fextunits.cpp src/qt/fext/fextunits.h src/qt/fext/fextwalletpublisher.cpp src/qt/fext/fextwalletpublisher.h"
FEXT_FORMS=$(git ls-files -- 'src/qt/forms/fext*.ui')
TEST_FILES=$(git ls-files -- 'src/test/fext_*' 'src/qt/test/fext*')
RECORD="the OP_RETURN record's node code"
RPC_FILES=$(git ls-files -- 'src/rpc/opreturn.h' 'src/rpc/opreturn.cpp')
RPC="the OP_RETURN record's rpc calls"
INTERFACE_FILES=$(git ls-files -- 'src/interfaces/opreturn.h')
FEXT="the FEXT GUI's code"

check_sample find_1 1 "rich text"
check_sample find_2 2 "labels in forms"
check_sample find_3 3 "HTML"
check_sample find_4 4 "opening URLs"
check_sample find_5 5 "commands and code"
check_sample find_6 6 "connections"
check_sample find_7 7 "text from bytes"
check_sample find_8 8 "logging"
check_sample find_9 9 "wallet calls"
check_sample find_10 10 "regular expressions and thread pools"
check_sample find_11 11 "transactions and wallet headers"
check_sample find_12 12 "text in tooltips and titles"
check_sample find_12_text 12text "text of banners, labels and buttons"
check_sample find_13 13 "translation"
check_sample find_14 14 "chained arg"
check_sample find_15 15 "functor invokeMethod"
check_sample find_16 16 "wallet and sending headers"
check_sample find_17 17 "switches of the record, files and commands"
check_sample find_18 18 "argument helpers that repeat their argument, and messages made in place"
check_sample find_19 19 "classes the release Qt lacks"
if [ ! -f "${SAMPLES}/check11calls.txt" ] || [ "$(find_11_calls "${SAMPLES}/check11calls.txt" | wc -l)" != 2 ]; then
    echo "Check 11 (the calls alone) does not find both calls in ${SAMPLES}/check11calls.txt."
    EXIT_CODE=1
fi
if [ ! -f "${SAMPLES}/check12box.txt" ] || [ -z "$(find_12_box "${SAMPLES}/check12box.txt")" ]; then
    echo "Check 12 (message boxes) does not find what it looks for in ${SAMPLES}/check12box.txt."
    EXIT_CODE=1
fi
for finder in find_1 find_3 find_4 find_5 find_6 find_7 find_8 find_9 find_10 find_11 find_11_calls find_12 find_12_box find_12_text find_13 find_14 find_15 find_16 find_17 find_18 find_19; do
    OUTPUT=$(${finder} "${SAMPLES}/good.txt")
    if [ -n "${OUTPUT}" ]; then
        echo "${finder} finds lines in ${SAMPLES}/good.txt, which breaks no check:"
        echo "${OUTPUT}"
        EXIT_CODE=1
    fi
done

run_check find_5 5 "run commands or load code" "${RECORD}" "${RECORD_FILES}"
run_check find_8 8 "write to the log except through src/opreturn/log.cpp" "${RECORD}" "${RECORD_FILES}" src/opreturn/log.cpp
run_check find_9 9 "call the wallet" "${RECORD}" "${RECORD_FILES}"
run_check find_10 10 "use regular expressions or thread pools" "${RECORD}" "${RECORD_FILES}"
run_check find_11 11 "build or send transactions, or include wallet headers" "${RECORD}" "${RECORD_FILES}"
run_check find_16 16 "include wallet headers or headers that send transactions" "${RECORD}" "${RECORD_FILES}"

run_check find_5 5 "run commands or load code" "${RPC}" "${RPC_FILES}"
run_check find_8 8 "write to the log" "${RPC}" "${RPC_FILES}"
run_check find_9 9 "call the wallet" "${RPC}" "${RPC_FILES}"
run_check find_10 10 "use regular expressions or thread pools" "${RPC}" "${RPC_FILES}"
run_check find_11 11 "build or send transactions, or include wallet headers" "${RPC}" "${RPC_FILES}"
run_check find_16 16 "include wallet headers or headers that send transactions" "${RPC}" "${RPC_FILES}"
run_check find_17 17 "call a switch of the record, or open files or run commands" "${RPC}" "${RPC_FILES}"
run_check find_18 18 "use helpers that repeat their argument, or make an error message in place" "${RPC}" "${RPC_FILES}"
run_check find_16 16 "include wallet headers or headers that send transactions" "the OP_RETURN record's interface" "${INTERFACE_FILES}"

run_check find_1 1 "use rich text" "${FEXT}" "${FEXT_FILES}"
run_check find_2 2 "have a QLabel that is not plain text or that opens links" "${FEXT}" "${FEXT_FORMS}"
run_check find_3 3 "use HTML" "${FEXT}" "${FEXT_FILES}"
run_check find_4 4 "open URLs or payment requests" "${FEXT}" "${FEXT_FILES}"
run_check find_5 5 "run commands or load code" "${FEXT}" "${FEXT_FILES}"
run_check find_6 6 "open network connections" "${FEXT}" "${FEXT_FILES}"
run_check find_7 7 "make text of bytes except in src/qt/fext/displaytext.cpp" "${FEXT}" "${FEXT_FILES}" src/qt/fext/displaytext.cpp
run_check find_8 8 "write to the log except through src/fext/log.cpp" "${FEXT}" "${FEXT_FILES}" src/fext/log.cpp
run_check find_9 9 "call the wallet" "${FEXT}" "${FEXT_FILES}"
run_check find_10 10 "use regular expressions or thread pools" "${FEXT}" "${FEXT_FILES}"
# shellcheck disable=SC2086
run_check find_11 11 "build or send transactions, or include wallet headers" "${FEXT}" "${FEXT_FILES}" ${LIBFEXT_QT_FILES}
run_check find_11_calls 11 "build or send transactions except in src/qt/fext/fextwalletpublisher.cpp" "${FEXT}" "$(tr ' ' '\n' <<< "${LIBFEXT_QT_FILES}")" src/qt/fext/fextwalletpublisher.cpp
run_check find_12 12 "put text other than translations into tooltips, titles or status lines" "${FEXT}" "${FEXT_FILES}"
run_check find_12_box 12 "show a QMessageBox except in src/qt/fext/displaytext.cpp" "${FEXT}" "${FEXT_FILES}" src/qt/fext/displaytext.cpp
run_check find_12_text 12 "put text other than translations into banners, labels or buttons" "${FEXT}" "${FEXT_QT_FILES}" \
    src/qt/fext/fextbanner.cpp src/qt/fext/fextbanner.h src/qt/fext/fextbannerarea.cpp src/qt/fext/displaytext.cpp
run_check find_13 13 "translate except through tr(), or name a Q_OBJECT class without Fext" "${FEXT}" "${FEXT_FILES}" src/qt/fext/main.cpp
run_check find_14 14 "chain .arg( calls" "${FEXT}" "${FEXT_FILES}"
run_check find_15 15 "use the functor form of QMetaObject::invokeMethod" "${FEXT}" "${FEXT_FILES}"
run_check find_19 19 "use a class that the release Qt lacks" "${FEXT}" "${FEXT_FILES}"

run_check find_10 10 "use regular expressions or thread pools" "the FEXT tests" "${TEST_FILES}"
run_check find_15 15 "use the functor form of QMetaObject::invokeMethod" "the FEXT tests" "${TEST_FILES}"
run_check find_19 19 "use a class that the release Qt lacks" "the FEXT tests" "${TEST_FILES}"

exit ${EXIT_CODE}
