#!/usr/bin/env python3
# Copyright (c) 2026 The Ferrite Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""A reference reader of FEC-20 tokens. It is an example to read and to test an indexer against, not a product.

It follows the OP_RETURN outputs of a Ferrite Core node that keeps the OP_RETURN index (-opreturnindex) in chain
order, applies the three FEC-20 operations (deploy, mint and transfer), keeps its position and its state in one JSON
file, and prints the balances as JSON. It survives reorganisations, restarts of the node and restarts of itself. The
node interprets nothing of the convention. The reader applies the FEC-20 rules, which the convention's repository
holds as a draft at the time of writing (doc/fec-20.md links it): it follows every rule that the draft decides, and
for each point that the draft leaves open it makes a choice of its own, named below. Those choices are not rules of
the convention, whose authors may settle each point differently (doc/fec-20.md lists every point).

The script calls only getblockhash, searchopreturns, gettxopreturns, decoderawtransaction, getdescriptorinfo and
deriveaddresses, and changes nothing on the node. It connects only to the host and port of --rpcurl: no proxy is used
and no redirect is followed.
Credentials are taken from --rpcuser/--rpcpassword, else (for a node on this computer only) from the .cookie file of
the data directory, read again before each call because the node writes a new one at every start.

Usage (Python 3.8+, standard library only), on the computer that runs the node (server=1, opreturnindex=1):
  python3 contrib/opreturn/fec20_reader.py --state fec20-state.json
  python3 contrib/opreturn/fec20_reader.py --state fec20-state.json --once
  python3 contrib/opreturn/fec20_reader.py --regtest --datadir /path/to/datadir --state s.json --once
Without --once it runs until stopped and prints the balances each time it has caught up with the node and they
changed. With --once it prints them once it has caught up, and ends.
"""
import argparse
import base64
import contextlib
import getpass
import http.client
import ipaddress
import json
import os
import re
import sys
import tempfile
import time
import urllib.parse

# --- The FEC-20 rules (draft), and this reader's choices on the points they leave open --------------------------------
# A comment that begins "Rule:" states a rule that the draft decides, which the reader follows. One that begins
# "Open:" names a point that the draft leaves open, and then the reader's CHOICE: a choice of this example, not a rule
# of the convention. Most are named constants; those that need no code of their own are stated here:
# - Rule: JSON white space may stand around the object and between its parts, and the keys may come in any order.
#   json.loads reads them so.
# - Rule: the coin value of the OP_RETURN output plays no part.
# - Rule: operations apply in chain order (block height, the transaction's position in its block, the output index),
#   only an operation in a block counts, and the operations of a replaced block are undone. The reader reads up to the
#   node's tip and applies the kept operations again after a reorganisation. How many confirmations to wait for is a
#   reader's choice: an indexer that waits for N passes to_height = tip height - N + 1 to searchopreturns
#   (doc/fec-20.md).
# - Rule: an "op" other than deploy, mint and transfer has no effect.
# - Open: whether operations before a given block height count. Choice: all count. The reader reads from height 0
#   unless --from-height names a later height, which suits only a chain without operations below it.
# - Open: whether a token is identified by its ticker alone, or by the block and position of its deploy. Choice: by
#   its ticker, compared without regard to case: the reader keeps each token under its ticker in lower case.
# - Open: the name of the key with which a transfer names its receiving output. Choice: until the rules name it, the
#   reader knows no such key, so any such key makes the transfer void (KEYS).
# - Open: whether an operation counts when the transaction's first input is signed without covering the outputs
#   (signature hash types NONE and SINGLE); the draft proposes that it is void. Choice: the reader does not check it.
#   gettxopreturns returns a transaction without its witness, where a segwit input keeps its signature: a reader that
#   applies the proposal reads the block with getblock at verbosity 2 on a node that keeps its blocks.

# Rule: an FEC-20 operation is the data of one OP_RETURN output that is well-formed UTF-8 JSON holding one object, in
# which every key and every value is a string, no key appears twice, and "p" is exactly this string (fec20_object).
# Anything else, another "p" such as fec-721 or fec-m among it, is not an FEC-20 operation.
PROTOCOL = "fec-20"
# Open: how the data is read from the script: every push joined, or one push in its shortest form with nothing else.
# Choice: one push in its shortest form with nothing else; an output whose data is pushed in any other way holds no
# FEC-20 operation for this reader. The node's flags cannot tell this alone: OP_0 and OP_RESERVED add nothing to the
# data and set no flag. one_push() tests it from a row's flags and sizes, pushed_data() from a whole script; the
# filter below is made for this choice.
ONE_PUSH_ONLY = True
# Open: whether JSON escapes (a backslash in a string) are allowed. Choice: data with a backslash is void, so that the
# byte filter below finds every operation that the reader applies. Such data is still an FEC-20 operation when its
# JSON is one, which counts for ACCEPT_SEVERAL_OPERATIONS.
ACCEPT_ESCAPES = False
# Rule: an operation without "v" is a version 1 operation, and "v":"2" marks a version 2 operation. The draft does not
# specify version 2 yet and gives no meaning to another value of "v", "1" included. Choice: an operation that has "v"
# is applied only when its value is in this set, which is empty: no such operation is applied.
APPLIED_VERSIONS = frozenset()
# Rule: the data of a version 1 operation is at most this many bytes; an operation with more data is void. (Open for
# version 2.) The limit applies to operations in blocks, whatever a node relays.
MAX_DATA_SIZE = 80
# Rule: the keys of each operation besides "p", "op" and "v"; "dec" is optional. A key that the reader does not know
# makes the operation void. The reader reads the keys of each operation as that operation's own: a key that only
# another operation has, such as "amt" in a deploy, is one it does not know there either.
COMMON_KEYS = frozenset({"p", "op", "v"})
KEYS = {"deploy": frozenset({"tick", "max", "lim", "dec"}), "mint": frozenset({"tick", "amt"}),
        "transfer": frozenset({"tick", "amt"})}
# Rule: "tick" is 1 to 8 bytes of printable ASCII with no space. Tickers are compared without regard to case, and a
# token is shown with its ticker in the case of its deploy.
TICKER = re.compile(r"[!-~]{1,8}\Z")
# Rule: this ticker is reserved in any case, and a deploy of it is void. It is written in lower case, as the reader
# keeps tickers.
RESERVED_TICKER = "fec"
# Rule: the sender is the address of the coin that the transaction's first input spends, which the node reports as
# the row's paid_by. A mint or a transfer whose transaction has no such address is void. The draft does not say what
# the address of a pay-to-public-key or a bare multisig coin is. The reader's reading: the address that paid_by gives
# the coin, so a pay-to-public-key coin has the address of its key's hash, and a bare multisig coin has none.
SENDER = "paid_by"
# Open: whether a deploy whose transaction has no sender's address is valid: a coinbase, the HogEx, or a first input
# whose coin has no address, such as a bare multisig coin. Choice: it counts, as the README says that a deploy does
# not require ownership.
DEPLOY_WITHOUT_SENDER = True
# Rule: "max", "lim", "amt" and "dec" are strings of decimal digits with no sign, no leading zero and no white space;
# "max", "lim" and "amt" are above zero. "dec" is optional, from 0 to MAX_DECIMALS. Without it a token has no decimals
# and every amount is a whole number; with "dec" above 0, an amount may have one point followed by at most "dec"
# digits. The draft does not say whether "max" and "lim" are amounts, and the convention's README says of each: "Must
# be an integer". The reader's reading: only "amt" is an amount, so a point in "max" or "lim" makes the deploy void.
# It keeps "max", "lim" and "amt" as exact ints in units of 10^-dec.
MAX_DECIMALS = 18
DECIMALS = re.compile(r"(0|[1-9][0-9]?)\Z")
# Open: how an amount below 1 is written. Choice: with one zero before the point ("0.5"); ".5" is void. Two more
# readings of the reader's own: a point needs a digit after it ("1." is void), and the digits after a point count as
# written ("1.50" has two, so it is void with "dec" of 1).
AMOUNT = re.compile(r"(0|[1-9][0-9]*)(?:\.([0-9]+))?\Z")
# Open: the largest number allowed: 2^64 - 1, or 20 digits. Choice: at most this many digits in all, the point not
# counted (the draft's second option), so that a token with decimals keeps a useful supply.
MAX_DIGITS = 20
# Open: whether "lim" may be left out of a deploy, and then equals "max". Choice: "lim" is required.
LIM_REQUIRED = True
# Rule: "lim" is not above "max", and a deploy of a ticker that already exists, in any case, is void, so the first in
# chain order counts. A mint's "amt" is not above the token's "lim"; a mint credits the sender, mints nothing when it
# would take the total minted past "max", and counts when it mints exactly what is left. A transfer whose "amt" is
# above the sender's balance moves nothing. apply() and deploy() apply these. Reading: a ticker "exists" once a valid
# deploy of it counts, so a void deploy (lim above max, for example) does not stop a later valid deploy of the ticker.
# Rule: without a key that names the receiving output, the receiver of a transfer is the first output, by index, that
# is not an OP_RETURN output: whose script does not begin with this opcode. decoderawtransaction gives an OP_RETURN
# output the type "nulldata" only when the rest of its script is pushes, so the reader tests the first byte. The draft
# does not say what a transfer does when its transaction has no such output. Choice: it moves nothing.
OP_RETURN = 0x6a
# Open: what happens when the receiving output pays no ordinary single address (for example bare multisig or
# pay-to-public-key). Choice: the receiver's address is taken as paid_by takes the sender's, so that the coin that
# received tokens can send them on: only these output types can receive. They are all the types of
# decoderawtransaction whose coin has an address in paid_by, a P2MR output ("witness_v2_p2mr") and one of a witness
# version that is not defined yet ("witness_unknown") among them. For each but "pubkey", decoderawtransaction
# gives the one address that paid_by gives its coin. A pay-to-public-key output ("pubkey") has none there: it
# receives at the address of its key's hash, which paid_by gives its coin and which the reader gets from the node
# (key_hash_address); one whose key the node refuses as not a valid public key cannot receive, and no coin of it can
# ever be spent. A bare multisig output ("multisig") cannot receive, since its coin has no sender's address, and
# neither can an output whose script has no address: one that moves coins into MWEB ("witness_mweb_pegin"), one in
# the form of the first output of a block's MWEB integrating transaction ("witness_mweb_hogaddr") and any other
# script ("nonstandard"). A transfer to an output that cannot receive moves nothing.
DESTINATION_TYPES = frozenset({"pubkey", "pubkeyhash", "scripthash", "witness_v0_keyhash", "witness_v0_scripthash",
                               "witness_v1_taproot", "witness_v2_p2mr", "witness_unknown"})
# Open: what happens when one transaction holds more than one FEC-20 operation: none counts, or each counts in output
# order. Choice: none counts. Only FEC-20 operations are counted, valid or not otherwise, each read as ONE_PUSH_ONLY
# says: another OP_RETURN output of the transaction, such as a text message, does not stop an operation from counting.
# Reading: the HogEx, which holds the data sent out of MWEB by every peg-out of a block, is one transaction like any
# other, so two operations sent out in one block are two operations in one transaction.
ACCEPT_SEVERAL_OPERATIONS = False

# The filter of searchopreturns. It must find every output that the reader can apply, and may find more: every
# operation it applies is one push, in a script with the flag push_only and neither multi_push nor number_push, of
# well-formed UTF-8 (utf8) of at most MAX_DATA_SIZE bytes that holds "fec-20" with its quotes, written without
# escapes. apply() tests the rest. The other FEC-20 operations of a transaction, which can make an operation void
# (ACCEPT_SEVERAL_OPERATIONS), are read from the transaction itself. The state file records the filter: a follower
# must never change it.
FILTER = {
    "text": '"' + PROTOCOL + '"',
    "flags": ["push_only", "utf8"],
    "not_flags": ["multi_push", "number_push"],
    "max_data_size": MAX_DATA_SIZE,
}

# --- The connection -------------------------------------------------------------------------------------------------

ALLOWED_METHODS = frozenset({"getblockhash", "searchopreturns", "gettxopreturns", "decoderawtransaction",
                             "getdescriptorinfo", "deriveaddresses"})
# chain -> (subdirectory of the data directory, default RPC port)
CHAINS = {"main": ("", 9573), "test": ("testnet4", 19573), "regtest": ("regtest", 19443)}
PAGE_SIZE = 1000           # outputs per call: the most searchopreturns returns
TIMEOUT = 120              # seconds for one HTTP request; a call of the six waits at most a few seconds
# The index or the node cannot answer now (-9: the node began to stop during a search): the same call is made again
# a second later.
TRY_LATER = {-1, -9, -20, -28}
# getdescriptorinfo and deriveaddresses refuse a descriptor they cannot read with this error; for pkh() of the key of a
# "pubkey" output, that is a key that is not a valid public key.
INVALID_KEY = -5
MAX_HEIGHT = 2147483647    # the highest from_height the node accepts
# Format 2 can have a missing P2MR destination or operations skipped during recovery. Neither can be
# reconstructed from the saved candidates alone. Format 3 starts with a fresh scan under the corrected rules.
STATE_FORMAT = 3
# What save_state writes, so that load_state can refuse any other file: the state's fields and their types, and
# those of each kept candidate (candidate()).
STATE_FIELDS = {"format": int, "genesis": str, "from_height": int, "filter": dict, "cursor": str,
                "through": (dict, type(None)), "operations": list}
CANDIDATE_FIELDS = {"height": int, "blockhash": str, "blockindex": int, "txid": str, "vout": int, "flags": list,
                    "script_size": int, "data_size": int, "data": str, "sender": (str, type(None)), "several": bool,
                    "destination": (str, type(None))}
HEX = re.compile(r"(?:[0-9a-f]{2})*\Z")
HEX64 = re.compile(r"[0-9a-f]{64}\Z")
# The shortest push of the data, as (the most bytes of data it takes, the bytes of the script besides the data):
# OP_RETURN and an opcode that is the length; OP_RETURN, OP_PUSHDATA1, OP_PUSHDATA2 or OP_PUSHDATA4 and the length
# in 1, 2 or 4 bytes.
PUSH_FORMS = ((75, 2), (255, 3), (65535, 4), (2 ** 32 - 1, 6))
# The opcodes that push data in pushed_data(): 1 to 75 is itself the length of the data; OP_PUSHDATA1, OP_PUSHDATA2
# and OP_PUSHDATA4 give the length in the next 1, 2 or 4 bytes.
MAX_DIRECT_PUSH = 75
PUSHDATA_WIDTHS = {0x4c: 1, 0x4d: 2, 0x4e: 4}


def fail(message):
    """Ends the script with one line. A text taken from a reply is in the message only through shown()."""
    print("fec20_reader: " + message, file=sys.stderr)
    sys.exit(1)


class RpcError(Exception):
    def __init__(self, code, message):
        super().__init__("error %d: %s" % (code, message))
        self.code = code


# The line for a reply that is not a node's, such as one of another program on the port.
NOT_A_NODE = "the node did not answer as a Ferrite Core node does"


def result_of(reply):
    """The result of a JSON-RPC reply, or RpcError for the error it holds. Any other reply ends the reader."""
    try:
        answer = json.loads(reply)
        if answer.get("error") is None:
            return answer["result"]
        code, message = answer["error"]["code"], answer["error"]["message"]
    except (ValueError, KeyError, TypeError, RecursionError):  # not JSON or too deep, a field missing or not a field
        fail(NOT_A_NODE)
    if not isinstance(code, int) or not isinstance(message, str):
        fail(NOT_A_NODE)
    raise RpcError(code, message)


def is_loopback(host):
    if host == "localhost":
        return True
    try:
        address = ipaddress.ip_address(host)
    except ValueError:
        return False
    return (getattr(address, "ipv4_mapped", None) or address).is_loopback


def parse_rpcurl(url):
    """(host, port) of an http://HOST:PORT/ URL."""
    try:
        parts = urllib.parse.urlsplit(url)
        port = parts.port
    except ValueError:  # a bracket that does not close, or a port that is not a number
        parts, port = None, None
    if (port is None or parts.scheme != "http" or not parts.hostname or "@" in parts.netloc
            or parts.path not in ("", "/") or parts.query):
        fail("--rpcurl must have the form http://HOST:PORT/ (the node serves no TLS)")
    return parts.hostname, port


def ask_password():
    """The RPC password, asked for when standard input is a terminal. Otherwise (a service, a pipe or a file) the
    reader ends with one line: without a terminal, getpass would print warnings, read standard input and fail at its
    end."""
    if not sys.stdin.isatty():
        fail("no password: pass --rpcpassword, or run the reader in a terminal to be asked for it")
    try:
        return getpass.getpass("RPC password: ")
    except EOFError:  # Ctrl-D instead of a password
        fail("no password: pass --rpcpassword, or type it when asked for it")


def default_datadir():
    if sys.platform == "win32":
        return os.path.join(os.environ.get("APPDATA", ""), "Ferrite")
    if sys.platform == "darwin":
        return os.path.expanduser("~/Library/Application Support/Ferrite")
    return os.path.expanduser("~/.ferrite")


class Node:
    """Sends JSON-RPC calls to one host and port. Only the methods in ALLOWED_METHODS are sent."""

    def __init__(self, args):
        self.chain = "regtest" if args.regtest else "test" if args.testnet else "main"
        subdir, port = CHAINS[self.chain]
        self.host, self.port = parse_rpcurl(args.rpcurl or "http://127.0.0.1:%d/" % port)
        self.cookie = None
        if args.rpcuser is not None:
            password = args.rpcpassword if args.rpcpassword is not None else ask_password()
            self.auth = (args.rpcuser, password)
        elif is_loopback(self.host):
            # The cookie is read only for a node on this computer: it is the key to that node.
            datadir = args.datadir if args.datadir is not None else default_datadir()
            self.cookie = os.path.join(datadir, subdir, ".cookie")
        else:
            fail("a node on another computer needs --rpcuser (the cookie is read only for a loopback host)")

    def _authorization(self):
        if self.cookie is None:
            user, password = self.auth
        else:
            try:
                with open(self.cookie, encoding="ascii") as f:
                    user, _, password = f.read().strip().partition(":")
            except (OSError, ValueError):
                return None
        token = base64.b64encode(("%s:%s" % (user, password)).encode("utf-8")).decode("ascii")
        return "Basic " + token

    def _post(self, body, authorization):
        """(HTTP status, body), or (None, b"") when the node cannot be reached."""
        connection = http.client.HTTPConnection(self.host, self.port, timeout=TIMEOUT)
        try:
            connection.request("POST", "/", body, {"Authorization": authorization, "Content-Type": "application/json"})
            response = connection.getresponse()
            return response.status, response.read()
        except (OSError, http.client.HTTPException):
            return None, b""
        finally:
            connection.close()

    def call(self, method, *params):
        """The result of one call. Waits while the node is down or starting, has written a new cookie, or is busy;
        raises RpcError for an error the node returned."""
        assert method in ALLOWED_METHODS, method
        body = json.dumps({"jsonrpc": "1.0", "id": 0, "method": method, "params": params})
        told = False
        while True:
            authorization = self._authorization()
            if authorization is None:
                status, reply = "no cookie file", b""
            else:
                status, reply = self._post(body, authorization)
            if status in (200, 404, 500) and reply.startswith(b"{"):
                return result_of(reply)
            if status == 403:
                fail("the node's -rpcwhitelist does not allow %s for this user" % method)
            if status == 401 and self.cookie is None:
                fail("RPC authentication failed (HTTP 401): check --rpcuser and --rpcpassword")
            if not told:
                print("fec20_reader: no answer from %s:%d (%s), trying again" % (self.host, self.port, status),
                      file=sys.stderr)
                told = True
            time.sleep(1)


# --- The state file ---------------------------------------------------------------------------------------------------

def has_fields(value, fields):
    """Whether a value read from JSON is an object with exactly these fields, each of its type."""
    return (isinstance(value, dict) and set(value) == set(fields)
            and all(isinstance(value[name], kind) for name, kind in fields.items()))


def check_state_directory(path):
    """Ends the reader at once, not after its first page, when the state file could not be written."""
    directory = os.path.dirname(os.path.abspath(path))
    if not os.path.isdir(directory):
        fail("the directory of the state file does not exist")
    if not os.access(directory, os.W_OK | os.X_OK):
        fail("the directory of the state file cannot be written")


def load_state(path, genesis, from_height):
    """The state kept in the file, or a new one. A file that is not a state file of this reader, or one made for
    another chain, height or filter, is refused."""
    try:
        with open(path, encoding="utf-8") as f:
            state = json.load(f)
    except FileNotFoundError:
        return {"format": STATE_FORMAT, "genesis": genesis, "from_height": from_height, "filter": FILTER,
                "cursor": "", "through": None, "operations": []}
    except OSError as e:  # a directory, or a file this user may not read
        fail("the state file cannot be read (%s)" % e.strerror)
    except ValueError:  # not UTF-8 or not JSON, an empty file among them
        state = None
    if isinstance(state, dict) and "format" in state and state["format"] != STATE_FORMAT:
        fail("the state file was made by another version of this reader. Use a new --state file with the same --from-height")
    if not has_fields(state, STATE_FIELDS) or not all(has_fields(op, CANDIDATE_FIELDS) and HEX.match(op["data"])
                                                      for op in state["operations"]):
        fail("the state file is not a state file of this reader")
    if state["genesis"] != genesis:
        fail("the state file belongs to another chain")
    if state["from_height"] != from_height:
        fail("the state file follows from another height; pass --from-height %d" % state["from_height"])
    if state["filter"] != FILTER:
        fail("the state file was made with another filter; start a new one")
    return state


def save_state(path, state):
    """Writes the whole state to a new file and puts it in place of the old one: a crash leaves the one or the
    other, never a mix. The position and the operations are always saved together."""
    directory = os.path.dirname(os.path.abspath(path))
    try:
        handle, temporary = tempfile.mkstemp(dir=directory, prefix=".fec20-state-")
    except OSError as e:
        fail("the state file cannot be written (%s)" % e.strerror)
    try:
        with os.fdopen(handle, "w", encoding="utf-8") as f:
            json.dump(state, f, sort_keys=True)
            f.flush()
            os.fsync(f.fileno())
        os.replace(temporary, path)
    except BaseException as e:  # also Ctrl-C: the old file stays, and no part of the new one is left behind
        with contextlib.suppress(FileNotFoundError):  # Ctrl-C just after os.replace: the new file is in place
            os.remove(temporary)
        if isinstance(e, OSError):
            fail("the state file cannot be written (%s)" % e.strerror)
        raise


# --- The operations ---------------------------------------------------------------------------------------------------

class Duplicate(ValueError):
    pass


def object_without_duplicates(pairs):
    """The object of a JSON text; Duplicate when a key appears twice, which the rules do not allow."""
    keys = [key for key, _ in pairs]
    if len(set(keys)) != len(keys):
        raise Duplicate()
    return dict(pairs)


def fec20_object(data):
    """The JSON object of data (bytes) that is an FEC-20 operation: well-formed UTF-8 JSON holding one object whose
    values are all strings, with no key twice and "p" equal to PROTOCOL. Otherwise None. Escapes are read as JSON
    reads them. The operation may still be void: apply() tests the rest."""
    try:
        operation = json.loads(data.decode("utf-8"), object_pairs_hook=object_without_duplicates)
    except (ValueError, RecursionError):  # also UnicodeDecodeError and Duplicate; RecursionError: nested too deep
        return None
    if not isinstance(operation, dict) or not all(isinstance(value, str) for value in operation.values()):
        return None
    return operation if operation.get("p") == PROTOCOL else None


def amount(value, decimals):
    """An amount ("amt") of a token with this many decimals, as an int in units of 10^-decimals, or None when it is
    not written as the rules and the choices above require, or is not above zero. The digits are counted before the
    conversion, so that no long string is converted."""
    match = AMOUNT.match(value) if isinstance(value, str) else None
    if match is None:
        return None
    whole, fraction = match.group(1), match.group(2) or ""
    if len(whole) + len(fraction) > MAX_DIGITS or len(fraction) > decimals:
        return None
    units = int(whole + fraction.ljust(decimals, "0"))
    return units if units > 0 else None


def whole_number(value, decimals):
    """The "max" or "lim" of a deploy of a token with this many decimals, in units of 10^-decimals as amount() gives
    an amount, or None when it is not a whole number written as the rules and the choices above require, or is not
    above zero. The reader reads only "amt" as an amount, so a point here makes the deploy void."""
    units = amount(value, 0)
    return None if units is None else units * 10 ** decimals


def decimals_of(value):
    """The "dec" of a deploy as an int, 0 when the deploy has none; None when it is not written as the rules
    require."""
    if value is None:
        return 0
    if not isinstance(value, str) or not DECIMALS.match(value) or int(value) > MAX_DECIMALS:
        return None
    return int(value)


def written(units, decimals):
    """An amount in units of 10^-decimals as the reader prints it: decimal digits and, for a token with decimals, a
    point followed by exactly that many digits."""
    if decimals == 0:
        return str(units)
    whole, fraction = divmod(units, 10 ** decimals)
    return "%d.%0*d" % (whole, decimals, fraction)


def ticker(value):
    """A ticker as the rules compare it, with its letters in lower case, or None when the rules do not allow it."""
    if not isinstance(value, str) or not TICKER.match(value):
        return None
    return value.lower()  # TICKER allows ASCII only, so only the letters A to Z change


def one_push(op):
    """Whether the output's script is OP_RETURN followed by one push of all its data in the shortest form, and
    nothing else. The flags say that the script is pushes only, with at most one data push and no number; the sizes
    show an OP_0 or an OP_RESERVED beside the push, and a push in a longer form than needed."""
    flags = op["flags"]
    if "push_only" not in flags or "multi_push" in flags or "number_push" in flags:
        return False
    besides_data = next((size for most, size in PUSH_FORMS if op["data_size"] <= most), None)
    return besides_data is not None and op["script_size"] == op["data_size"] + besides_data


def pushed_data(script):
    """The data of an output's script (bytes) when the script is OP_RETURN followed by one push of all its data in
    the shortest form, and nothing else; otherwise None. one_push() tells the same from a row's flags and sizes."""
    if len(script) < 2 or script[0] != OP_RETURN:
        return None
    opcode, header = script[1], 2
    if opcode in PUSHDATA_WIDTHS:
        header += PUSHDATA_WIDTHS[opcode]
        size = int.from_bytes(script[2:header], "little")
    elif 1 <= opcode <= MAX_DIRECT_PUSH:
        size = opcode
    else:  # OP_0, OP_RESERVED, a number or an opcode that pushes nothing
        return None
    shortest = next(besides for most, besides in PUSH_FORMS if size <= most)
    if header != shortest or len(script) != header + size:
        return None
    return script[header:]


def is_op_return(script_hex):
    """Whether an output script given in hex is an OP_RETURN script: its first byte is OP_RETURN."""
    return bytes.fromhex(script_hex[:2]) == bytes([OP_RETURN])


def candidate(row):
    """What the reader keeps of a row that the filter returned: the facts its operation depends on. step() fills in
    "several" and "destination", which it reads from the transaction."""
    return {"height": row["height"], "blockhash": row["blockhash"], "blockindex": row["blockindex"],
            "txid": row["txid"], "vout": row["vout"], "flags": row["flags"], "script_size": row["script_size"],
            "data_size": row["data_size"], "data": row["data"], "sender": row[SENDER].get("address"),
            "several": False, "destination": None}


def transaction_facts(node, outputs):
    """What the rows of one transaction need from its outputs (those of decoderawtransaction), found in one pass over
    them: the numbers of the outputs that hold an FEC-20 operation, valid or not otherwise (ACCEPT_SEVERAL_OPERATIONS),
    and the receiver of a transfer (destination()). Each script is read once, so the pass takes time in proportion to
    the size of the transaction, which consensus bounds to 1,000,000 bytes without its witness."""
    fec20_outputs, receiving = set(), None
    for output in outputs:
        script = output["scriptPubKey"]["hex"]
        if not is_op_return(script):
            if receiving is None:
                receiving = output  # the first output, by index, that is not an OP_RETURN output
            continue
        data = pushed_data(bytes.fromhex(script))
        if data is not None and fec20_object(data) is not None:
            fec20_outputs.add(output["n"])
    return fec20_outputs, destination(node, receiving)


def destination(node, output):
    """The receiver of a transfer whose receiving output is this output of decoderawtransaction: its address, if it is
    of a type in DESTINATION_TYPES and has exactly one address. None when it cannot receive, and when the transaction
    has no output that is not an OP_RETURN output (output is None)."""
    if output is None:
        return None
    script = output["scriptPubKey"]
    if script.get("type") not in DESTINATION_TYPES:
        return None
    if script["type"] == "pubkey":
        # The script is the push of the key and OP_CHECKSIG: one byte before the key and one after it.
        return key_hash_address(node, script["hex"][2:-2])
    addresses = script.get("addresses") or ([script["address"]] if "address" in script else [])
    return addresses[0] if len(addresses) == 1 else None


def key_hash_address(node, key):
    """The address of the hash of a public key given in hex, which paid_by gives a coin that pays to the key, or None
    when the node refuses the key. getdescriptorinfo gives the checksum of the descriptor pkh(<key>), which
    deriveaddresses needs to give its address."""
    descriptor = "pkh(%s)" % key
    try:
        checksum = node.call("getdescriptorinfo", descriptor)["checksum"]
        return node.call("deriveaddresses", "%s#%s" % (descriptor, checksum))[0]
    except RpcError as e:
        # Not a valid public key, such as one that is not a point of the curve. Without this the error would read as
        # that of gettxopreturns for a transaction that left the chain, and the reader would ask again forever.
        if e.code != INVALID_KEY:
            raise
        return None


def apply(tokens, op):
    """Applies one candidate to the tokens, in chain order. Returns what it did, or why it did nothing."""
    if ONE_PUSH_ONLY and not one_push(op):
        return "not an FEC-20 operation: the data is not one push"
    data = bytes.fromhex(op["data"])
    operation = fec20_object(data)
    if operation is None:
        return "not an FEC-20 operation"
    if op["several"] and not ACCEPT_SEVERAL_OPERATIONS:
        return "void: the transaction holds another FEC-20 operation"
    if "v" in operation and operation["v"] not in APPLIED_VERSIONS:
        return "not applied: version %s" % shown(operation["v"])
    if len(data) > MAX_DATA_SIZE:
        return "void: more than %d bytes" % MAX_DATA_SIZE
    if not ACCEPT_ESCAPES and b"\\" in data:
        return "void: an escape"
    kind = operation.get("op")
    if kind not in KEYS:
        return "no effect: not deploy, mint or transfer"
    if set(operation) - COMMON_KEYS - KEYS[kind]:
        return "void %s: a key the reader does not know" % kind
    tick = ticker(operation.get("tick"))
    if tick is None:
        return "void %s: no ticker, or one the rules do not allow" % kind
    if kind == "deploy":
        return deploy(tokens, op, operation, tick)
    token = tokens.get(tick)
    if token is None:
        return "void %s: not deployed" % kind
    value = amount(operation.get("amt"), token["dec"])
    if value is None:
        return "void %s: amt" % kind
    if op["sender"] is None:
        return "void %s: the sender has no address" % kind
    balances = token["balances"]
    if kind == "mint":
        if value > token["lim"] or token["minted"] + value > token["max"]:
            return "void mint: above the limit"
        token["minted"] += value
        balances[op["sender"]] = balances.get(op["sender"], 0) + value
        return "mint %s %s" % (written(value, token["dec"]), shown(token["tick"]))
    if op["destination"] is None:
        return "void transfer: no output that can receive"
    if balances.get(op["sender"], 0) < value:
        return "void transfer: above the balance"
    balances[op["sender"]] -= value
    balances[op["destination"]] = balances.get(op["destination"], 0) + value
    return "transfer %s %s" % (written(value, token["dec"]), shown(token["tick"]))


def deploy(tokens, op, operation, tick):
    """Applies a deploy whose ticker, in lower case, is tick (apply())."""
    if tick == RESERVED_TICKER:
        return "void deploy: the ticker is reserved"
    if tick in tokens:
        return "void deploy: the ticker exists"
    if op["sender"] is None and not DEPLOY_WITHOUT_SENDER:
        return "void deploy: the sender has no address"
    decimals = decimals_of(operation.get("dec"))
    if decimals is None:
        return "void deploy: dec"
    most, limit = whole_number(operation.get("max"), decimals), whole_number(operation.get("lim"), decimals)
    if limit is None and "lim" not in operation and not LIM_REQUIRED:
        limit = most
    if most is None or limit is None or limit > most:
        return "void deploy: max and lim"
    tokens[tick] = {"tick": operation["tick"], "dec": decimals, "max": most, "lim": limit, "minted": 0, "balances": {}}
    return "deploy %s" % shown(operation["tick"])


def shown(text):
    """A text from the chain, such as a ticker, as a JSON string of printable ASCII: safe to print anywhere."""
    return json.dumps(text, ensure_ascii=True)


def replay(operations):
    """The tokens after every kept candidate, applied from the first."""
    tokens = {}
    for op in operations:
        apply(tokens, op)
    return tokens


def report(tokens, through):
    """The balances as JSON text: each token under its ticker as its deploy wrote it, with its "dec" and every amount
    as a string (written()). Addresses and tickers come from the chain, so they are printed with every character that
    is not printable ASCII escaped."""
    result = {"through": through, "tokens": {}}
    for token in sorted(tokens.values(), key=lambda kept: kept["tick"]):
        decimals = token["dec"]
        result["tokens"][token["tick"]] = {
            "dec": str(decimals), "max": written(token["max"], decimals), "lim": written(token["lim"], decimals),
            "minted": written(token["minted"], decimals),
            "balances": {address: written(value, decimals)
                         for address, value in sorted(token["balances"].items()) if value > 0},
        }
    return json.dumps(result, indent=2, sort_keys=True, ensure_ascii=True)


# --- The follower -----------------------------------------------------------------------------------------------------

class ChainChanged(Exception):
    """A transaction of the page was not found: the chain changed meanwhile, so the page is read again."""


class Reader:
    """Follows searchopreturns with FILTER in order "asc", as doc/opreturn-index.md says a follower does: the same
    filter and from_height on every call, the "next" of the answer before, and after error -5 the block hashes of the
    kept operations, newest first, but never that of the newest kept block. The state changes only in memory here;
    the caller saves it."""

    def __init__(self, node, state, page_size):
        self.node, self.state, self.page_size = node, state, page_size
        self.read = None  # the txid and the transaction_facts() of the transaction read last (facts_of())

    def search(self, cursor):
        return self.node.call("searchopreturns", FILTER, "asc", cursor, self.page_size, self.state["from_height"],
                              None, 1)

    def recover(self):
        """The cursor's block left the active chain: go on after the newest kept block that is whole and still on it.
        A block hash as the cursor means "after all of that block", and a page can end inside a block, so the newest
        kept block may be kept in part: it is never tried. If it were, and it were on the chain again by now, the
        node would answer, and the block's other operations would never be read. Returns the answer, the cursor that
        gave it and the height up to which the kept operations stay (-1: none)."""
        blocks = sorted({(op["height"], op["blockhash"]) for op in self.state["operations"]}, reverse=True)
        for height, blockhash in blocks[1:]:
            try:
                return self.search(blockhash), blockhash, height
            except RpcError as e:
                if e.code != -5:
                    raise
        return self.search(""), "", -1

    def outputs_of(self, txid):
        """The outputs of a transaction of the page, as decoderawtransaction lists them: gettxopreturns at verbosity 2
        gives the transaction without its witness and MWEB data."""
        try:
            transaction = self.node.call("gettxopreturns", txid, 2)["hex"]
        except RpcError as e:
            if e.code != -5:
                raise
            raise ChainChanged()  # the transaction left the chain since the page was read
        return self.node.call("decoderawtransaction", transaction)["vout"]

    def facts_of(self, txid):
        """transaction_facts() of a transaction of the page. The rows of a transaction come one after another, also
        from one page to the next, so the reader keeps the facts of the transaction it read last: it reads a
        transaction once, however many rows it has (again only when a reorganisation or a restart of the reader
        brings its rows back after others), and keeps one at a time."""
        if self.read is None or self.read[0] != txid:
            self.read = (txid, transaction_facts(self.node, self.outputs_of(txid)))
        return self.read[1]

    def step(self):
        """Reads one page. Returns the answer, the new candidates, and whether older operations were dropped."""
        cursor, keep = self.state["cursor"], None
        try:
            answer = self.search(cursor)
        except RpcError as e:
            if e.code != -5:
                raise
            answer, cursor, keep = self.recover()
        check_complete(answer)
        new = []
        for row in answer["rows"]:
            op = candidate(row)
            operation = fec20_object(bytes.fromhex(row["data"]))
            transfer = operation is not None and operation.get("op") == "transfer"
            if transfer or (operation is not None and row["opreturns"] > 1):
                # The cost of a transaction is linear in its size, whatever the number of its rows: facts_of() reads
                # it once (gettxopreturns and decoderawtransaction, at most 1,000,000 bytes without its witness, and
                # two calls more for a receiving output that pays to a public key) and finds in one pass over its
                # outputs what each of its rows needs. Each row then takes constant time: its own data is at most
                # MAX_DATA_SIZE bytes (the filter), and the facts are a set and an address.
                fec20_outputs, receiver = self.facts_of(row["txid"])
                # Another output holds an FEC-20 operation when the set holds an output besides this row's. Its size
                # tells it in constant time: the set holds this row's output too when the row is one push.
                others = len(fec20_outputs) - (1 if row["vout"] in fec20_outputs else 0)
                op["several"] = others > 0
                if transfer:
                    op["destination"] = receiver
            new.append(op)
        operations = self.state["operations"]
        if keep is not None:
            operations = [op for op in operations if op["height"] <= keep]
        self.state = dict(self.state, operations=operations + new, cursor=answer.get("next", cursor),
                          through=answer.get("tip", self.state["through"]))
        return answer, new, keep is not None


def check_complete(answer):
    """The balances need every operation: a gap, or a row whose paying coin is not known, ends the reader before
    anything of the answer is saved."""
    for gap in answer["gaps"]:
        fail("the node does not hold the OP_RETURN outputs of heights %d to %d (%s), so the balances cannot be "
             "complete; run the reader on a node that does not prune" % (gap["from"], gap["to"], shown(gap["reason"])))
    for row in answer["rows"]:
        if row["paid_by"]["type"] not in ("script", "coinbase", "hogex"):
            fail("the node does not know the coin that paid for %s (paid_by %s), so its sender is not known; run the "
                 "reader on a node that does not prune" % (shown(row["txid"]), shown(row["paid_by"]["type"])))


def tell(told, message):
    """Prints a line about waiting once, until the reason changes; returns what was told."""
    if message != told:
        print("fec20_reader: waiting: " + message, file=sys.stderr, flush=True)
    return message


def chain_of(node):
    """The hash of block 0, which names the chain; asked again while the node cannot answer yet."""
    told = None
    while True:
        try:
            genesis = node.call("getblockhash", 0)
        except RpcError as e:
            if e.code not in TRY_LATER:
                fail("the node refused getblockhash: %s" % shown(str(e)))
            told = tell(told, shown(str(e)))
            time.sleep(1)
            continue
        if not isinstance(genesis, str) or not HEX64.match(genesis):
            fail(NOT_A_NODE)
        return genesis


def main():
    parser = argparse.ArgumentParser(description="A reference reader of FEC-20 tokens (an example, not a product).")
    parser.add_argument("--state", required=True, help="the file that keeps the reader's position and state")
    parser.add_argument("--rpcurl", help="http://HOST:PORT/ of the node (default: this computer, the chain's port)")
    parser.add_argument("--datadir", help="the node's data directory, for its .cookie (loopback hosts only)")
    parser.add_argument("--rpcuser", help="an RPC user, for example a service account")
    parser.add_argument("--rpcpassword", help="its password (asked for when --rpcuser is given without it)")
    parser.add_argument("--testnet", action="store_true", help="the test network")
    parser.add_argument("--regtest", action="store_true", help="a regression test network")
    parser.add_argument("--from-height", type=int, default=0, help="the first height to read (default: 0)")
    parser.add_argument("--once", action="store_true", help="end once caught up with the node")
    parser.add_argument("--verbose", action="store_true", help="say on standard error what each candidate did")
    # For tests: a small page and a limit on the calls make the reader stop in the middle of the history.
    parser.add_argument("--page-size", type=int, default=PAGE_SIZE, help=argparse.SUPPRESS)
    parser.add_argument("--max-calls", type=int, default=0, help=argparse.SUPPRESS)
    args = parser.parse_args()
    if args.testnet and args.regtest:
        fail("--testnet and --regtest exclude each other")
    if not 1 <= args.page_size <= PAGE_SIZE or not 0 <= args.from_height <= MAX_HEIGHT:
        fail("--page-size must be from 1 to %d and --from-height from 0 to %d" % (PAGE_SIZE, MAX_HEIGHT))
    check_state_directory(args.state)

    node = Node(args)
    reader = Reader(node, load_state(args.state, chain_of(node), args.from_height), args.page_size)
    tokens = replay(reader.state["operations"])
    printed, calls, told = None, 0, None
    while True:
        calls += 1
        try:
            answer, new, reorganised = reader.step()
        except ChainChanged:
            continue
        except RpcError as e:
            if e.code == -32601:
                fail("the node does not keep the OP_RETURN index: start it with -opreturnindex")
            if e.code not in TRY_LATER:
                # A fault of this reader, or a state file whose cursor the node does not accept.
                fail("the node refused a call: %s" % shown(str(e)))
            told = tell(told, shown(str(e)))
            time.sleep(1)
            continue
        if "waiting" in answer:
            # The answer stops before a height the index has not read yet, or the node is behind the cursor. Told
            # once for each reason, not for each height, while the index or the node catches up.
            told = tell(told, "the node's answers wait (%s)" % shown(answer["waiting"]["reason"]))
        else:
            told = None
        save_state(args.state, reader.state)
        if reorganised:
            # Blocks left the chain: apply the operations that are still on it again, from the first.
            print("fec20_reader: reorganisation: applying the kept operations again", file=sys.stderr)
            tokens = replay(reader.state["operations"])
        else:
            for op in new:
                result = apply(tokens, op)
                if args.verbose:
                    print("%d %d %d %s: %s" % (op["height"], op["blockindex"], op["vout"], op["txid"], result),
                          file=sys.stderr)
        caught_up = not answer["more"] and "waiting" not in answer
        if caught_up:
            text = report(tokens, reader.state["through"])
            if args.once:
                print(text)
                return
            if text != printed:
                print(text, flush=True)
                printed = text
        elif args.max_calls and calls >= args.max_calls:
            return
        if not answer["more"]:
            time.sleep(1)


if __name__ == "__main__":
    try:
        main()
    except KeyboardInterrupt:
        # Stopped with Ctrl-C, the way to stop it without --once: the state file holds the last page saved whole.
        sys.exit(130)
