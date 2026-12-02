#!/usr/bin/env python3
"""Reproduce a public test wallet without calling CupidCoin's wallet code."""

import argparse
import ctypes
import ctypes.util
import hashlib
import os
from pathlib import Path
import struct
import subprocess
import sys

from cryptography.hazmat.primitives.ciphers.aead import AESGCM


# This seed and passphrase are public test data. Never use this key for funds.
SEED = bytes(range(32))
PASSPHRASE = b"CupidCoin public wallet fixture"
SALT = bytes(range(0x20, 0x30))
NONCE = bytes(range(0x40, 0x4C))
FIXTURE_PATH = Path(__file__).with_name("wallet_v1_fixture.hpp")


def argon2_key(password, salt):
    """Derive v1's key with the reference Argon2 library, not OpenSSL."""
    name = ctypes.util.find_library("argon2")
    if name is None:
        raise RuntimeError("The reference libargon2 is required for regeneration")
    library = ctypes.CDLL(name)
    derive = library.argon2id_hash_raw
    derive.argtypes = [
        ctypes.c_uint32, ctypes.c_uint32, ctypes.c_uint32,
        ctypes.c_void_p, ctypes.c_size_t, ctypes.c_void_p, ctypes.c_size_t,
        ctypes.c_void_p, ctypes.c_size_t,
    ]
    derive.restype = ctypes.c_int
    output = ctypes.create_string_buffer(32)
    password_buffer = ctypes.create_string_buffer(password)
    salt_buffer = ctypes.create_string_buffer(salt)
    result = derive(
        3, 65536, 4, password_buffer, len(password),
        salt_buffer, len(salt), output, 32,
    )
    if result != 0:
        raise RuntimeError(f"Reference Argon2id failed: {result}")
    return output.raw


def gcrypt_encrypt(key, nonce, plaintext, associated_data):
    """Assemble AES-256-GCM ciphertext and tag with Libgcrypt."""
    name = ctypes.util.find_library("gcrypt")
    if name is None:
        raise RuntimeError("Libgcrypt is required for regeneration")
    library = ctypes.CDLL(name)
    library.gcry_check_version.argtypes = [ctypes.c_char_p]
    library.gcry_check_version.restype = ctypes.c_char_p
    version = library.gcry_check_version(None).decode("ascii")
    library.gcry_strerror.argtypes = [ctypes.c_uint]
    library.gcry_strerror.restype = ctypes.c_char_p
    library.gcry_cipher_map_name.argtypes = [ctypes.c_char_p]
    library.gcry_cipher_map_name.restype = ctypes.c_int
    library.gcry_cipher_open.argtypes = [
        ctypes.POINTER(ctypes.c_void_p), ctypes.c_int,
        ctypes.c_int, ctypes.c_uint,
    ]
    library.gcry_cipher_open.restype = ctypes.c_uint
    library.gcry_cipher_close.argtypes = [ctypes.c_void_p]
    library.gcry_cipher_close.restype = None
    for name in ("setkey", "setiv", "authenticate", "gettag"):
        function = getattr(library, "gcry_cipher_" + name)
        function.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.c_size_t]
        function.restype = ctypes.c_uint
    library.gcry_cipher_encrypt.argtypes = [
        ctypes.c_void_p, ctypes.c_void_p, ctypes.c_size_t,
        ctypes.c_void_p, ctypes.c_size_t,
    ]
    library.gcry_cipher_encrypt.restype = ctypes.c_uint

    def checked(result):
        if result:
            raise RuntimeError(library.gcry_strerror(result).decode("utf-8"))

    context = ctypes.c_void_p()
    # GCRY_CIPHER_MODE_GCM = 9 in Libgcrypt's public gcrypt.h.
    checked(library.gcry_cipher_open(
        ctypes.byref(context), library.gcry_cipher_map_name(b"AES256"), 9, 0))
    try:
        checked(library.gcry_cipher_setkey(
            context, ctypes.create_string_buffer(key), len(key)))
        checked(library.gcry_cipher_setiv(
            context, ctypes.create_string_buffer(nonce), len(nonce)))
        if associated_data:
            checked(library.gcry_cipher_authenticate(
                context, ctypes.create_string_buffer(associated_data),
                len(associated_data)))
        output = ctypes.create_string_buffer(len(plaintext))
        checked(library.gcry_cipher_encrypt(
            context, output, len(plaintext),
            ctypes.create_string_buffer(plaintext), len(plaintext)))
        tag = ctypes.create_string_buffer(16)
        checked(library.gcry_cipher_gettag(context, tag, 16))
        return output.raw + tag.raw, version
    finally:
        library.gcry_cipher_close(context)


def openssl_command(executable, arguments, data=None):
    # Avoid inheriting user provider configuration into this public fixture.
    environment = dict(os.environ, OPENSSL_CONF=os.devnull)
    return subprocess.run(
        [executable, *arguments], input=data, stdout=subprocess.PIPE,
        stderr=subprocess.PIPE, env=environment, check=True,
    ).stdout


def fixed_key(executable):
    private_pem = openssl_command(executable, [
        "genpkey", "-algorithm", "ML-DSA-65",
        "-pkeyopt", "hexseed:" + SEED.hex(),
        "-provider", "default", "-provparam", "ml-dsa.output_formats=seed-only",
    ])
    public_der = openssl_command(executable, [
        "pkey", "-pubout", "-outform", "DER", "-provider", "default",
    ], private_pem)
    # SubjectPublicKeyInfo: ML-DSA-65 OID, then a 1,952-byte BIT STRING.
    prefix = bytes.fromhex("308207b2300b0609608648016503040312038207a100")
    if len(public_der) != len(prefix) + 1952 or not public_der.startswith(prefix):
        raise RuntimeError("Unexpected ML-DSA-65 public-key encoding")
    if not private_pem.startswith(b"-----BEGIN PRIVATE KEY-----\n"):
        raise RuntimeError("Unexpected private-key encoding")
    return private_pem, public_der[len(prefix):]


def cxx_hex(name, value):
    encoded = value.hex()
    chunks = [encoded[i:i + 96] for i in range(0, len(encoded), 96)]
    lines = [f"inline constexpr std::string_view {name} ="]
    lines += [f'    "{chunk}"' for chunk in chunks]
    return "\n".join(lines) + ";\n"


def fixture_header(wallet, public_key, owner, key, no_aad_tag):
    text = (
        "// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.\n"
        "// Public disposable test key. Generated by generate_wallet_v1_fixture.py.\n"
        "// See wallet_v1_fixture.md for independent implementation provenance.\n"
        "#pragma once\n"
        "#include <string_view>\n\n"
        "namespace cupid::test_data {\n"
        'inline constexpr std::string_view WALLET_V1_PASSPHRASE =\n'
        f'    "{PASSPHRASE.decode("ascii")}";\n'
    )
    for name, value in [
        ("WALLET_V1_FILE_HEX", wallet),
        ("WALLET_V1_PUBLIC_KEY_HEX", public_key),
        ("WALLET_V1_OWNER_HEX", owner),
        ("WALLET_V1_KDF_KEY_HEX", key),
        ("WALLET_V1_NO_AAD_TAG_HEX", no_aad_tag),
    ]:
        text += "\n" + cxx_hex(name, value)
    return text + "} // namespace cupid::test_data\n"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--openssl", default="openssl",
                        help="OpenSSL 3.5+ executable for the disposable ML-DSA key")
    parser.add_argument("--write", action="store_true",
                        help="replace the generated header; the default only compares")
    args = parser.parse_args()
    private_pem, public_key = fixed_key(args.openssl)
    key = argon2_key(PASSPHRASE, SALT)
    header = b"CUPWLT\x01\x00" + SALT + NONCE + struct.pack("<I", len(private_pem))
    if len(header) != 40:
        raise RuntimeError("Unexpected wallet header size")
    ciphertext, gcrypt_version = gcrypt_encrypt(key, NONCE, private_pem, header)
    without_aad, _ = gcrypt_encrypt(key, NONCE, private_pem, b"")
    # Python cryptography uses OpenSSL for GCM, independently from Libgcrypt.
    if ciphertext != AESGCM(key).encrypt(NONCE, private_pem, header):
        raise RuntimeError("Libgcrypt and cryptography disagree on AES-GCM output")
    if AESGCM(key).decrypt(NONCE, ciphertext, header) != private_pem:
        raise RuntimeError("Independent decryption changed the private-key payload")
    if ciphertext[:-16] != without_aad[:-16]:
        raise RuntimeError("Associated data unexpectedly changed ciphertext bytes")
    wallet = header + ciphertext
    tag = b"CupidCoin/key/v1"
    owner = hashlib.sha3_384(
        struct.pack("<I", len(tag)) + tag + struct.pack("<H", 1) + public_key
    ).digest()
    expected = fixture_header(wallet, public_key, owner, key, without_aad[-16:])
    if args.write:
        FIXTURE_PATH.write_text(expected, encoding="ascii", newline="\n")
    elif FIXTURE_PATH.read_text(encoding="ascii") != expected:
        raise RuntimeError("The stored wallet fixture differs from regeneration")
    import cryptography
    from cryptography.hazmat.backends.openssl.backend import backend
    print(f"Fixture {'written' if args.write else 'matched'}: {len(wallet)} bytes")
    print(f"Wallet SHA-256: {hashlib.sha256(wallet).hexdigest()}")
    print(f"Public owner: {owner.hex()}")
    print(f"Argon2 key: {key.hex()} (public test password)")
    print(f"Libgcrypt: {gcrypt_version}")
    print(f"cryptography: {cryptography.__version__}; {backend.openssl_version_text()}")
    print(openssl_command(args.openssl, ["version"]).decode("ascii").strip())
    print(f"Python: {sys.version.split()[0]}")


if __name__ == "__main__":
    main()
