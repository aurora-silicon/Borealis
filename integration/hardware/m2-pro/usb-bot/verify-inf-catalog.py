#!/usr/bin/env python3
# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: MIT
"""Verify a MakeCat CTL contains the SHA-256 digest of one INF member."""

from __future__ import annotations

import argparse
import dataclasses
import hashlib
import json
import pathlib
import shutil
import subprocess
import sys
import tempfile


PKCS7_SIGNED_DATA = "1.2.840.113549.1.7.2"
MICROSOFT_CTL = "1.3.6.1.4.1.311.10.1"
SPC_INDIRECT_DATA = "1.3.6.1.4.1.311.2.1.4"
SHA256 = "2.16.840.1.101.3.4.2.1"
MESSAGE_DIGEST = "1.2.840.113549.1.9.4"
RSA_ENCRYPTION = "1.2.840.113549.1.1.1"


class CatalogError(ValueError):
    pass


@dataclasses.dataclass(frozen=True)
class Node:
    tag_class: int
    constructed: bool
    tag: int
    value: bytes
    children: tuple["Node", ...]
    encoded: bytes

    def walk(self):
        yield self
        for child in self.children:
            yield from child.walk()


def _parse_one(data: bytes, offset: int, limit: int) -> tuple[Node, int]:
    start = offset
    if offset >= limit:
        raise CatalogError("truncated DER identifier")
    identifier = data[offset]
    offset += 1
    tag_class = identifier >> 6
    constructed = bool(identifier & 0x20)
    tag = identifier & 0x1F
    if tag == 0x1F:
        tag = 0
        while True:
            if offset >= limit:
                raise CatalogError("truncated high-tag identifier")
            octet = data[offset]
            offset += 1
            tag = (tag << 7) | (octet & 0x7F)
            if not octet & 0x80:
                break
    if offset >= limit:
        raise CatalogError("truncated DER length")
    length_octet = data[offset]
    offset += 1
    if length_octet == 0x80:
        raise CatalogError("indefinite lengths are forbidden in DER")
    if length_octet & 0x80:
        count = length_octet & 0x7F
        if count == 0 or count > 4 or offset + count > limit:
            raise CatalogError("invalid DER long-form length")
        length = int.from_bytes(data[offset : offset + count], "big")
        if length < 128:
            raise CatalogError("non-minimal DER length")
        offset += count
    else:
        length = length_octet
    end = offset + length
    if end > limit:
        raise CatalogError("DER value extends past its container")
    value = data[offset:end]
    children: list[Node] = []
    if constructed:
        child_offset = offset
        while child_offset < end:
            child, child_offset = _parse_one(data, child_offset, end)
            children.append(child)
        if child_offset != end:
            raise CatalogError("constructed DER value has trailing bytes")
    return Node(tag_class, constructed, tag, value, tuple(children), data[start:end]), end


def parse_der(data: bytes) -> Node:
    root, end = _parse_one(data, 0, len(data))
    if end != len(data):
        raise CatalogError("catalog has trailing bytes")
    return root


def _oid(node: Node) -> str | None:
    if node.tag_class != 0 or node.tag != 6 or not node.value:
        return None
    first = node.value[0]
    components = [min(first // 40, 2), first - min(first // 40, 2) * 40]
    current = 0
    for octet in node.value[1:]:
        current = (current << 7) | (octet & 0x7F)
        if not octet & 0x80:
            components.append(current)
            current = 0
    if current:
        raise CatalogError("truncated object identifier")
    return ".".join(str(component) for component in components)


def _contains_oid(node: Node, expected: str) -> bool:
    return any(_oid(candidate) == expected for candidate in node.walk())


def _indirect_digests(attribute: Node) -> list[bytes]:
    digests: list[bytes] = []
    for candidate in attribute.walk():
        if candidate.tag_class != 0 or candidate.tag != 16:
            continue
        if len(candidate.children) != 2:
            continue
        algorithm, digest = candidate.children
        if algorithm.tag_class != 0 or algorithm.tag != 16:
            continue
        if not algorithm.children or _oid(algorithm.children[0]) != SHA256:
            continue
        if digest.tag_class == 0 and digest.tag == 4 and len(digest.value) == 32:
            digests.append(digest.value)
    return digests


def _direct_attribute(node: Node, oid: str) -> Node:
    matches = [
        child
        for child in node.children
        if child.tag_class == 0
        and child.tag == 16
        and child.children
        and _oid(child.children[0]) == oid
    ]
    if len(matches) != 1:
        raise CatalogError(f"expected one signed attribute {oid}, found {len(matches)}")
    return matches[0]


def _verify_signature(
    root: Node,
    catalog_path: pathlib.Path,
    expected_signer_cert: pathlib.Path | None,
    openssl: str,
) -> str:
    try:
        signed_data = root.children[1].children[0]
        content_info = signed_data.children[2]
        signer_set = signed_data.children[-1]
        if signer_set.tag_class != 0 or signer_set.tag != 17:
            raise CatalogError("PKCS#7 signerInfos is not a SET")
        if len(signer_set.children) != 1:
            raise CatalogError(f"expected one PKCS#7 signer, found {len(signer_set.children)}")
        signer = signer_set.children[0]
        digest_algorithm = signer.children[2]
        signed_attributes = signer.children[3]
        signature_algorithm = signer.children[4]
        signature = signer.children[5]
        content_wrapper = content_info.children[1]
        content = content_wrapper.children[0]
    except (IndexError, AttributeError) as error:
        raise CatalogError("unsupported PKCS#7 SignedData structure") from error
    if _oid(content_info.children[0]) != MICROSOFT_CTL:
        raise CatalogError("PKCS#7 contentInfo is not a Microsoft CTL")
    if _oid(digest_algorithm.children[0]) != SHA256:
        raise CatalogError("PKCS#7 signer does not use SHA-256")
    if _oid(signature_algorithm.children[0]) != RSA_ENCRYPTION:
        raise CatalogError("PKCS#7 signer does not use RSA")
    if signed_attributes.tag_class != 2 or signed_attributes.tag != 0:
        raise CatalogError("PKCS#7 signed attributes are absent")
    if signature.tag_class != 0 or signature.tag != 4:
        raise CatalogError("PKCS#7 signature is not an OCTET STRING")

    digest_attribute = _direct_attribute(signed_attributes, MESSAGE_DIGEST)
    try:
        digest = digest_attribute.children[1].children[0]
    except IndexError as error:
        raise CatalogError("malformed PKCS#7 messageDigest attribute") from error
    calculated_content_digest = hashlib.sha256(content.value).digest()
    if digest.tag_class != 0 or digest.tag != 4 or digest.value != calculated_content_digest:
        raise CatalogError("PKCS#7 messageDigest does not cover the CTL content")

    # SignedAttributes is IMPLICIT [0] in SignerInfo, but the RSA signature is
    # calculated over the DER SET OF encoding.  The length/value bytes are
    # unchanged; only the one-byte A0 identifier becomes universal SET (31).
    if not signed_attributes.encoded or signed_attributes.encoded[0] != 0xA0:
        raise CatalogError("unsupported signed-attributes DER identifier")
    signed_set = b"\x31" + signed_attributes.encoded[1:]

    with tempfile.TemporaryDirectory(prefix="aurora-inf-catalog-") as temporary:
        directory = pathlib.Path(temporary)
        certificates = directory / "certificates.pem"
        public_key = directory / "signer-public.pem"
        leaf_der = directory / "signer.der"
        signature_path = directory / "signature.bin"
        signed_set_path = directory / "signed-attributes.der"
        try:
            subprocess.run(
                [
                    openssl,
                    "pkcs7",
                    "-inform",
                    "DER",
                    "-in",
                    str(catalog_path),
                    "-print_certs",
                    "-out",
                    str(certificates),
                ],
                check=True,
                text=True,
                capture_output=True,
            )
            subject = subprocess.run(
                [
                    openssl,
                    "x509",
                    "-in",
                    str(certificates),
                    "-noout",
                    "-subject",
                    "-nameopt",
                    "RFC2253",
                ],
                check=True,
                text=True,
                capture_output=True,
            ).stdout.strip()
            subprocess.run(
                [
                    openssl,
                    "x509",
                    "-in",
                    str(certificates),
                    "-pubkey",
                    "-noout",
                    "-out",
                    str(public_key),
                ],
                check=True,
                text=True,
                capture_output=True,
            )
            subprocess.run(
                [
                    openssl,
                    "x509",
                    "-in",
                    str(certificates),
                    "-outform",
                    "DER",
                    "-out",
                    str(leaf_der),
                ],
                check=True,
                text=True,
                capture_output=True,
            )
        except subprocess.CalledProcessError as error:
            raise CatalogError(f"OpenSSL could not extract the catalog signer: {error.stderr}") from error
        if expected_signer_cert is not None:
            expected = expected_signer_cert.read_bytes()
            if leaf_der.read_bytes() != expected:
                raise CatalogError("catalog signer does not match the pinned OEM test certificate")
        signature_path.write_bytes(signature.value)
        signed_set_path.write_bytes(signed_set)
        try:
            subprocess.run(
                [
                    openssl,
                    "dgst",
                    "-sha256",
                    "-verify",
                    str(public_key),
                    "-signature",
                    str(signature_path),
                    str(signed_set_path),
                ],
                check=True,
                text=True,
                capture_output=True,
            )
        except subprocess.CalledProcessError as error:
            raise CatalogError("catalog RSA signature verification failed") from error
    return subject


def verify(
    catalog_path: pathlib.Path,
    member_path: pathlib.Path,
    expected_signer_cert: pathlib.Path | None = None,
    allow_additional_members: bool = False,
    openssl: str = "openssl",
) -> dict[str, object]:
    catalog = catalog_path.read_bytes()
    member = member_path.read_bytes()
    root = parse_der(catalog)
    if root.tag_class != 0 or root.tag != 16 or len(root.children) != 2:
        raise CatalogError("catalog is not a PKCS#7 ContentInfo sequence")
    if _oid(root.children[0]) != PKCS7_SIGNED_DATA:
        raise CatalogError("catalog is not PKCS#7 signedData")
    if not _contains_oid(root, MICROSOFT_CTL):
        raise CatalogError("signed content is not a Microsoft CTL")
    signer_subject = _verify_signature(
        root, catalog_path, expected_signer_cert, openssl
    )

    attributes = [
        node
        for node in root.walk()
        if node.tag_class == 0
        and node.tag == 16
        and node.children
        and _oid(node.children[0]) == SPC_INDIRECT_DATA
    ]
    if not attributes:
        raise CatalogError("catalog contains no SPC indirect-data members")
    if not allow_additional_members and len(attributes) != 1:
        raise CatalogError(
            f"expected one SPC indirect-data member, found {len(attributes)}"
        )
    expected = hashlib.sha256(member).digest()
    digests = [digest for attribute in attributes for digest in _indirect_digests(attribute)]
    if expected not in digests:
        raise CatalogError(
            "catalog does not contain the requested member digest: "
            f"member={expected.hex()} catalog_digests={[digest.hex() for digest in digests]}"
        )
    return {
        "gate": "pass",
        "catalog": catalog_path.name,
        "catalog_sha256": hashlib.sha256(catalog).hexdigest(),
        "member": member_path.name,
        "member_sha256": expected.hex(),
        "digest_algorithm": "SHA256",
        "member_count": 1,
        "content_type": MICROSOFT_CTL,
        "signature": "RSA-SHA256 verified",
        "signer_subject": signer_subject,
        "additional_members_allowed": allow_additional_members,
    }


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--catalog", type=pathlib.Path, required=True)
    parser.add_argument("--member", type=pathlib.Path, required=True)
    parser.add_argument("--expected-signer-cert", type=pathlib.Path)
    parser.add_argument("--allow-additional-members", action="store_true")
    parser.add_argument("--openssl", default=shutil.which("openssl") or "openssl")
    parser.add_argument("--json", action="store_true")
    arguments = parser.parse_args()
    try:
        result = verify(
            arguments.catalog,
            arguments.member,
            arguments.expected_signer_cert,
            arguments.allow_additional_members,
            arguments.openssl,
        )
    except (OSError, CatalogError, subprocess.SubprocessError) as error:
        print(f"INF catalog gate: FAIL: {error}", file=sys.stderr)
        return 1
    if arguments.json:
        print(json.dumps(result, indent=2, sort_keys=True))
    else:
        print(
            "INF catalog gate: PASS "
            f"{result['member']} sha256={result['member_sha256']}"
        )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
