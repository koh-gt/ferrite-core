#!/usr/bin/env python3
# Copyright (c) 2026 The Ferrite Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""A reference reader of FEC-20 tokens. It is an example to read and to test an indexer against, not a product.

It follows the OP_RETURN outputs of a Ferrite Core node that keeps the OP_RETURN index (-opreturnindex) in chain
order, applies the three fec-20 operations of the convention's README (deploy, mint and transfer) under the
assumptions named below, keeps its position and its state in one JSON file, and prints the balances as JSON. It
survives reorganisations, restarts of the node and restarts of itself. The node interprets nothing of the
convention: every rule applied here is an assumption of this example, not a rule of the convention, and the
convention's authors may settle each point differently (doc/fec-20.md lists them).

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

# --- The assumptions of this example, one for each point it had to settle --------------------------------------------
# Each is an ASSUMPTION OF THIS EXAMPLE, chosen so that the reader is deterministic. It is not a rule of FEC-20.
# Most are named constants; the three that need no code of their own are stated here:
# - Key order and white space: the keys may come in any order, and the JSON may hold any white space that JSON
#   allows, also before and after the object (the README allows spaces). json.loads reads it so.
# - Burned coins: the value of the OP_RETURN output plays no part; an output that burns coins carries an operation as
#   any other does.
# - Confirmations: an operation counts once a block holds it. The reader reads up to the node's tip and applies the
#   kept operations again after a reorganisation; an indexer that waits for N confirmations passes to_height = tip
#   height - N + 1 to searchopreturns (doc/fec-20.md).

# Assumption of this example: "p" must be exactly this string. Other values (such as fec-721 or fec-m) are ignored.
PROTOCOL = "fec-20"
# Assumption of this example: the README asks for JSON "smaller than 80 bytes"; longer data is not an operation.
MAX_DATA_SIZE = 79
# Assumption of this example: the JSON is the data of one push with nothing beside it, written in the shortest form
# (one_push). The flags cannot tell this alone: OP_0 and OP_RESERVED add nothing to the data and set no flag. A
# push written in a longer form than needed is not an operation either.
ONE_PUSH_ONLY = True
# Assumption of this example: data with a backslash is not an operation. JSON escapes such as "fec\u002d20" are then
# never accepted, so the byte filter below finds every operation.
ACCEPT_ESCAPES = False
# Assumption of this example: an object that repeats a key is not an operation.
ACCEPT_DUPLICATE_KEYS = False
# Assumption of this example: the amounts max, lim and amt are strings of decimal digits without a leading zero, from
# 1 to this bound. A JSON number, a sign, a fraction or white space makes the operation invalid. A deploy with max
# and lim both at this bound is longer than MAX_DATA_SIZE, so the largest deploy has smaller amounts.
MAX_AMOUNT = 2 ** 64 - 1
# Assumption of this example: a ticker is one or more printable ASCII characters other than the space, so that no
# invisible character, direction control or letter of another script can make a second ticker that looks like the
# first; MAX_DATA_SIZE alone bounds its length. Tickers are compared exactly, byte for byte, without folding case.
TICKER = re.compile(r"[!-~]+\Z")
FOLD_TICKER_CASE = False
# Assumption of this example: the sender is the address of the coin that the transaction's first input spends, which
# the node reports as the row's paid_by. A coin whose script has no address cannot send a mint or a transfer; a
# deploy needs no sender.
SENDER = "paid_by"
# Assumption of this example: the destination of a transfer is the first output of the transaction, counted from
# output 0, whose type is not one of DESTINATION_SKIPS. A transfer to the sender is valid.
DESTINATION_SKIPS = frozenset({"nulldata"})
# Assumption of this example: the receiver's address is taken as paid_by takes the sender's, so that the coin that
# received tokens can send them on, as doc/fec-20.md recommends. Only these output types can receive. For each but
# "pubkey", decoderawtransaction gives the one address that paid_by gives its coin. A pay-to-public-key output
# ("pubkey") has none there: it receives at the address of its key's hash, which paid_by gives its coin and which the
# reader gets from the node (key_hash_address); one whose key the node refuses as not a valid public key cannot
# receive, and no coin of it can ever be spent. A bare multisig output ("multisig") cannot receive, since its coin
# has no sender's address.
DESTINATION_TYPES = frozenset({"pubkey", "pubkeyhash", "scripthash", "witness_v0_keyhash", "witness_v0_scripthash",
                               "witness_v1_taproot", "witness_unknown"})
# Assumption of this example: a transaction with more than one OP_RETURN output carries no operation.
ACCEPT_SEVERAL_OPRETURNS = False
# Assumption of this example: an operation in a coinbase or in the HogEx is read as in any other transaction. Neither
# has a sender's address, so a mint or a transfer there is invalid, and a deploy, which the README says does not
# require ownership, counts. A transaction that moves coins into MWEB counts like any other, with its first input as
# the sender.
ACCEPT_COINBASE = True
ACCEPT_HOGEX = True
# Assumption of this example: a deploy needs lim, and lim may not exceed max. A mint above lim, or above what is left
# of max, mints nothing; a transfer above the sender's balance moves nothing.
LIM_REQUIRED = True
# Assumption of this example: keys other than p, op, tick, max, lim and amt are ignored, but every value, also one of
# an unknown key, must be a string: the README writes keys and values in double quotes.
IGNORE_UNKNOWN_KEYS = True

# The filter of searchopreturns. It must find every output the assumptions above can accept, and may find more:
# every accepted operation is one push, in a script with the flag push_only and neither multi_push nor number_push,
# of well-formed UTF-8 (utf8) of at most MAX_DATA_SIZE bytes that holds "fec-20" with its quotes, written without
# escapes. apply() tests the rest. The state file records the filter: a follower must never change it.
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
STATE_FORMAT = 1
# What save_state writes, so that load_state can refuse any other file: the state's fields and their types, and
# those of each kept candidate (candidate()).
STATE_FIELDS = {"format": int, "genesis": str, "from_height": int, "filter": dict, "cursor": str,
                "through": (dict, type(None)), "operations": list}
CANDIDATE_FIELDS = {"height": int, "blockhash": str, "blockindex": int, "txid": str, "vout": int, "opreturns": int,
                    "flags": list, "script_size": int, "data_size": int, "data": str, "payer": str,
                    "sender": (str, type(None)), "destination": (str, type(None))}
HEX = re.compile(r"(?:[0-9a-f]{2})*\Z")
HEX64 = re.compile(r"[0-9a-f]{64}\Z")
AMOUNT = re.compile(r"[1-9][0-9]*\Z")
# The shortest push of the data, as (the most bytes of data it takes, the bytes of the script besides the data):
# OP_RETURN and an opcode that is the length; OP_RETURN, OP_PUSHDATA1, OP_PUSHDATA2 or OP_PUSHDATA4 and the length
# in 1, 2 or 4 bytes.
PUSH_FORMS = ((75, 2), (255, 3), (65535, 4), (2 ** 32 - 1, 6))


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
        fail("the state file has another format")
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
    keys = [key for key, _ in pairs]
    if not ACCEPT_DUPLICATE_KEYS and len(set(keys)) != len(keys):
        raise Duplicate()
    return dict(pairs)


def parse_operation(data_hex):
    """The JSON object in an output's data, when it can be an fec-20 operation: well-formed UTF-8 of at most
    MAX_DATA_SIZE bytes, an object whose values are all strings, with "p" equal to PROTOCOL. Otherwise None."""
    data = bytes.fromhex(data_hex)
    if len(data) > MAX_DATA_SIZE or (not ACCEPT_ESCAPES and b"\\" in data):
        return None
    try:
        operation = json.loads(data.decode("utf-8"), object_pairs_hook=object_without_duplicates)
    except ValueError:  # also UnicodeDecodeError and Duplicate
        return None
    if not isinstance(operation, dict) or not all(isinstance(value, str) for value in operation.values()):
        return None
    if not IGNORE_UNKNOWN_KEYS and set(operation) - {"p", "op", "tick", "max", "lim", "amt"}:
        return None
    if operation.get("p") != PROTOCOL:
        return None
    return operation


def amount(value):
    """An amount written as the assumptions require, as an int, or None. The length is checked before the
    conversion, so that no string of any length is converted."""
    if not isinstance(value, str) or not AMOUNT.match(value) or len(value) > len(str(MAX_AMOUNT)):
        return None
    return int(value) if int(value) <= MAX_AMOUNT else None


def ticker(value):
    """A ticker written as the assumptions require, folded if they fold it, or None."""
    if not isinstance(value, str) or not TICKER.match(value):
        return None
    return value.lower() if FOLD_TICKER_CASE else value


def one_push(op):
    """Whether the output's script is OP_RETURN followed by one push of all its data in the shortest form, and
    nothing else. The flags say that the script is pushes only, with at most one data push and no number; the sizes
    show an OP_0 or an OP_RESERVED beside the push, and a push in a longer form than needed."""
    flags = op["flags"]
    if "push_only" not in flags or "multi_push" in flags or "number_push" in flags:
        return False
    besides_data = next((size for most, size in PUSH_FORMS if op["data_size"] <= most), None)
    return besides_data is not None and op["script_size"] == op["data_size"] + besides_data


def candidate(row):
    """What the reader keeps of a row that the filter returned: the facts its operation depends on."""
    return {"height": row["height"], "blockhash": row["blockhash"], "blockindex": row["blockindex"],
            "txid": row["txid"], "vout": row["vout"], "opreturns": row["opreturns"], "flags": row["flags"],
            "script_size": row["script_size"], "data_size": row["data_size"], "data": row["data"],
            "payer": row["paid_by"]["type"], "sender": row[SENDER].get("address"), "destination": None}


def destination(node, txid):
    """The destination of a transfer: the address of the first output that is not an OP_RETURN output, if that output
    is of a type in DESTINATION_TYPES and has exactly one address. gettxopreturns at verbosity 2 gives the
    transaction, decoderawtransaction its outputs."""
    transaction = node.call("decoderawtransaction", node.call("gettxopreturns", txid, 2)["hex"])
    for output in transaction["vout"]:
        script = output["scriptPubKey"]
        if script.get("type") in DESTINATION_SKIPS:
            continue
        if script.get("type") not in DESTINATION_TYPES:
            return None
        if script["type"] == "pubkey":
            # The script is the push of the key and OP_CHECKSIG: one byte before the key and one after it.
            return key_hash_address(node, script["hex"][2:-2])
        addresses = script.get("addresses") or ([script["address"]] if "address" in script else [])
        return addresses[0] if len(addresses) == 1 else None
    return None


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
    if op["payer"] == "coinbase" and not ACCEPT_COINBASE:
        return "ignored: in a coinbase"
    if op["payer"] == "hogex" and not ACCEPT_HOGEX:
        return "ignored: in the HogEx"
    if op["opreturns"] > 1 and not ACCEPT_SEVERAL_OPRETURNS:
        return "ignored: the transaction has several OP_RETURN outputs"
    if ONE_PUSH_ONLY and not one_push(op):
        return "ignored: the data is not one push"
    operation = parse_operation(op["data"])
    if operation is None:
        return "ignored: not an fec-20 operation"
    tick = ticker(operation.get("tick"))
    if tick is None:
        return "invalid: no ticker, or one of other characters"
    kind = operation.get("op")
    if kind == "deploy":
        most, limit = amount(operation.get("max")), amount(operation.get("lim"))
        if limit is None and "lim" not in operation and not LIM_REQUIRED:
            limit = most
        if most is None or limit is None or limit > most:
            return "invalid deploy: max and lim"
        if tick in tokens:
            return "invalid deploy: the ticker exists"
        tokens[tick] = {"max": most, "lim": limit, "minted": 0, "balances": {}}
        return "deploy %s" % shown(tick)
    if kind not in ("mint", "transfer"):
        return "ignored: unknown operation"
    token = tokens.get(tick)
    value = amount(operation.get("amt"))
    if token is None:
        return "invalid %s: not deployed" % kind
    if value is None:
        return "invalid %s: amt" % kind
    if op["sender"] is None:
        return "invalid %s: the sender has no address" % kind
    balances = token["balances"]
    if kind == "mint":
        if value > token["lim"] or token["minted"] + value > token["max"]:
            return "invalid mint: above the limit"
        token["minted"] += value
        balances[op["sender"]] = balances.get(op["sender"], 0) + value
        return "mint %d %s" % (value, shown(tick))
    if op["destination"] is None:
        return "invalid transfer: no destination"
    if balances.get(op["sender"], 0) < value:
        return "invalid transfer: above the balance"
    balances[op["sender"]] -= value
    balances[op["destination"]] = balances.get(op["destination"], 0) + value
    return "transfer %d %s" % (value, shown(tick))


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
    """The balances as JSON text. Amounts are strings; addresses and tickers come from the chain, so they are printed
    with every character that is not printable ASCII escaped."""
    result = {"through": through, "tokens": {}}
    for tick, token in sorted(tokens.items()):
        result["tokens"][tick] = {
            "max": str(token["max"]), "lim": str(token["lim"]), "minted": str(token["minted"]),
            "balances": {address: str(value) for address, value in sorted(token["balances"].items()) if value > 0},
        }
    return json.dumps(result, indent=2, sort_keys=True, ensure_ascii=True)


# --- The follower -----------------------------------------------------------------------------------------------------

class ChainChanged(Exception):
    """A transaction of the page was not found: the chain changed meanwhile, so the page is read again."""


class Reader:
    """Follows searchopreturns with FILTER in order "asc", as doc/opreturn-index.md says a follower does: the same
    filter and from_height on every call, the "next" of the answer before, and after error -5 the block hashes of the
    kept operations, newest first. The state changes only in memory here; the caller saves it."""

    def __init__(self, node, state, page_size):
        self.node, self.state, self.page_size = node, state, page_size

    def search(self, cursor):
        return self.node.call("searchopreturns", FILTER, "asc", cursor, self.page_size, self.state["from_height"],
                              None, 1)

    def recover(self):
        """The cursor's block left the active chain: go on after the newest kept block that is still on it. Returns
        the answer, the cursor that gave it and the height up to which the kept operations stay (-1: none)."""
        blocks = sorted({(op["height"], op["blockhash"]) for op in self.state["operations"]}, reverse=True)
        for height, blockhash in blocks:
            try:
                return self.search(blockhash), blockhash, height
            except RpcError as e:
                if e.code != -5:
                    raise
        return self.search(""), "", -1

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
            operation = parse_operation(row["data"])
            if operation is not None and operation.get("op") == "transfer":
                try:
                    op["destination"] = destination(self.node, row["txid"])
                except RpcError as e:
                    if e.code != -5:
                        raise
                    raise ChainChanged()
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
