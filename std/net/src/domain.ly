extern fn lyraDomainToAscii(value: String, service: Bool): String;
extern fn lyraDomainToUnicode(value: String): String;

/// Convert a Unicode DNS host name to canonical ASCII labels with nontransitional UTS #46 mapping.
/// Validates DNS label lengths and preserves a final root dot.
pub fn domainToAscii(value: String): Result<String, NetError> {
    val domain = lyraDomainToAscii(value, false)
    if domain == "" { Err(invalidAddress("IDNA", "invalid internationalized DNS hostname")) }
    else { Ok(domain) }
}

/// Convert a DNS host name to its normalized Unicode spelling after validating its ASCII representation.
pub fn domainToUnicode(value: String): Result<String, NetError> {
    val domain = lyraDomainToUnicode(value)
    if domain == "" { Err(invalidAddress("IDNA", "invalid internationalized DNS hostname")) }
    else { Ok(domain) }
}
