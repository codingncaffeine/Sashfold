#pragma once

// Whether an .xpi is what its signer signed. A signed .xpi carries a list
// of its files with a digest of each (META-INF/manifest.mf), a digest of
// that list (META-INF/mozilla.sf), and a PKCS #7 signature over that
// (META-INF/mozilla.rsa) by a certificate made for the one add-on — its
// common name is the add-on's id — under Mozilla's add-on signing root.
//
// All of it is checked: the signature, the chain up to the root kept here
// (never one the package brings), the two digests, and every file of the
// archive against the list — a file the list does not name is as much a
// fault as one whose digest is wrong. Digests are read as SHA-256 where
// the lists give one.

#include "core/Zip.h"
#include "ext/Package.h"

#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace sashfold::ext {

struct XpiSignature {
    // None: the archive carries no signature. Verified: all of the above
    // holds. Broken: a signature is there and something of it does not.
    Signature state = Signature::None;
    std::string signer; // the add-on's id, as the signing certificate names it
    std::string problem; // why it is broken
};

XpiSignature check_xpi_signature(ZipArchive const& archive);

// The signing roots to trust, as DER certificates, in place of Mozilla's:
// for a test, whose packages are signed under a root of its own. An empty
// list puts Mozilla's back.
void use_xpi_roots(std::vector<std::vector<std::uint8_t>> roots);

}
