package io.github.khirohis.flutter_turbo_fetch

import java.util.Locale

internal data class ValidatedHttpRequest(
    val url: String,
    val method: String,
    val headers: List<Pair<String, String>>,
    val body: ByteArray?
)

/**
 * Engine-agnostic pre-flight validator shared by Android OkHttp3 and Cronet executors.
 *
 * Enforces the cross-platform invariants defined in `specs/architectures/native-layer.md`:
 * non-empty requestId, strict RFC 9110 tchar method/header names, http/https URL without
 * userinfo/whitespace/control characters, strict IPv4/IPv6/port validation, fragment stripping,
 * printable ASCII + HTAB header values, and rejection of non-empty GET/HEAD bodies.
 */
internal object TurboHttpRequestValidator {
    fun validateAndNormalize(request: TurboHttpRequest): ValidatedHttpRequest {
        if (request.requestId.isEmpty()) {
            throw IllegalArgumentException("Request ID must not be empty.")
        }

        val method = validateAndNormalizeMethod(request.method)
        val normalizedUrl = validateAndNormalizeHttpUrl(request.url)

        val validatedHeaders = ArrayList<Pair<String, String>>(request.headers.size)
        for ((rawKey, rawValue) in request.headers) {
            if (rawKey == null || rawValue == null) {
                continue
            }
            validateHeaderName(rawKey)
            validateHeaderValue(rawKey, rawValue)
            validatedHeaders.add(rawKey to rawValue)
        }

        val rawBody = request.body
        if ((method == "GET" || method == "HEAD") && rawBody != null && rawBody.isNotEmpty()) {
            throw IllegalArgumentException("$method requests must not include a non-empty request body.")
        }

        return ValidatedHttpRequest(
            url = normalizedUrl,
            method = method,
            headers = validatedHeaders,
            body = rawBody
        )
    }

    fun isAllowedRedirectHttpUrl(url: String): Boolean {
        if (url.isEmpty()) {
            return false
        }
        for (ch in url) {
            if (ch <= '\u0020' || ch == '\u007f') {
                return false
            }
        }
        val schemeSep = url.indexOf("://")
        if (schemeSep <= 0) {
            return false
        }
        val scheme = url.substring(0, schemeSep).lowercase(Locale.ROOT)
        if (scheme != "http" && scheme != "https") {
            return false
        }
        val authorityStart = schemeSep + 3
        val authorityEnd = findAuthorityEnd(url, authorityStart)
        if (authorityEnd <= authorityStart) {
            return false
        }
        val authority = url.substring(authorityStart, authorityEnd)
        if (authority.indexOf('@') >= 0) {
            return false
        }
        return validateHostAndPort(authority, throwOnError = false)
    }

    private fun validateAndNormalizeMethod(rawMethod: String): String {
        if (rawMethod.isEmpty()) {
            throw IllegalArgumentException("HTTP method must not be empty.")
        }
        for (ch in rawMethod) {
            if (!isTokenChar(ch)) {
                throw IllegalArgumentException("Invalid character in HTTP method.")
            }
        }
        return rawMethod.uppercase(Locale.ROOT)
    }

    private fun validateAndNormalizeHttpUrl(url: String): String {
        if (url.isEmpty()) {
            throw IllegalArgumentException("Request URL must not be empty.")
        }
        for (ch in url) {
            if (ch <= '\u0020' || ch == '\u007f') {
                throw IllegalArgumentException("Request URL must not contain whitespace or control characters.")
            }
        }

        val schemeSep = url.indexOf("://")
        if (schemeSep <= 0) {
            throw IllegalArgumentException("Request URL must specify an http or https scheme.")
        }
        val scheme = url.substring(0, schemeSep).lowercase(Locale.ROOT)
        if (scheme != "http" && scheme != "https") {
            throw IllegalArgumentException("Unsupported URL scheme. Only http and https are supported.")
        }

        val authorityStart = schemeSep + 3
        val authorityEnd = findAuthorityEnd(url, authorityStart)
        if (authorityEnd <= authorityStart) {
            throw IllegalArgumentException("Request URL must specify a non-empty host.")
        }
        val authority = url.substring(authorityStart, authorityEnd)
        if (authority.indexOf('@') >= 0) {
            // Do not echo raw URL or credentials into error messages.
            throw IllegalArgumentException("Request URL must not contain credentials in authority.")
        }

        validateHostAndPort(authority, throwOnError = true)

        val fragmentIndex = url.indexOf('#', authorityEnd)
        return if (fragmentIndex >= 0) {
            url.substring(0, fragmentIndex)
        } else {
            url
        }
    }

    private fun findAuthorityEnd(url: String, start: Int): Int {
        var idx = start
        while (idx < url.length) {
            val ch = url[idx]
            if (ch == '/' || ch == '?' || ch == '#') {
                return idx
            }
            idx++
        }
        return url.length
    }

    private fun validateHostAndPort(authority: String, throwOnError: Boolean): Boolean {
        fun fail(message: String): Boolean {
            if (throwOnError) {
                throw IllegalArgumentException(message)
            }
            return false
        }

        if (authority.isEmpty()) {
            return fail("Request URL must specify a non-empty host.")
        }

        val host: String
        val portPart: String?
        if (authority[0] == '[') {
            val closeBracket = authority.indexOf(']')
            if (closeBracket <= 1) {
                return fail("Malformed IPv6 literal in request URL.")
            }
            host = authority.substring(1, closeBracket)
            if (!isValidIpv6Literal(host)) {
                return fail("Malformed IPv6 literal in request URL.")
            }
            val remainder = authority.substring(closeBracket + 1)
            portPart = when {
                remainder.isEmpty() -> null
                remainder[0] == ':' -> remainder.substring(1)
                else -> return fail("Malformed authority after IPv6 literal in request URL.")
            }
        } else {
            if (authority.indexOf('[') >= 0 || authority.indexOf(']') >= 0) {
                return fail("Malformed bracket character in request URL host.")
            }
            val firstColon = authority.indexOf(':')
            if (firstColon >= 0) {
                if (authority.indexOf(':', firstColon + 1) >= 0) {
                    return fail("Malformed host or unbracketed IPv6 address in request URL.")
                }
                host = authority.substring(0, firstColon)
                portPart = authority.substring(firstColon + 1)
            } else {
                host = authority
                portPart = null
            }
            if (!isValidHostNameOrIpv4(host)) {
                return fail("Invalid host in request URL.")
            }
        }

        if (portPart != null && !isValidPort(portPart)) {
            return fail("Invalid port in request URL.")
        }
        return true
    }

    private fun isValidPort(portPart: String): Boolean {
        if (portPart.isEmpty() || portPart.length > 5) {
            return false
        }
        var value = 0
        for (ch in portPart) {
            if (ch !in '0'..'9') {
                return false
            }
            value = value * 10 + (ch - '0')
        }
        return value in 1..65535
    }

    private fun isValidHostNameOrIpv4(host: String): Boolean {
        if (host.isEmpty() || host.startsWith('.')) {
            return false
        }
        val trimmedTrailingDot = if (host.endsWith('.')) host.dropLast(1) else host
        if (trimmedTrailingDot.isEmpty()) {
            return false
        }

        val labels = trimmedTrailingDot.split('.')
        var allNumericLabels = true
        for (label in labels) {
            if (label.isEmpty() || label.startsWith('-') || label.endsWith('-')) {
                return false
            }
            var labelNumeric = true
            for (ch in label) {
                val isDigit = ch in '0'..'9'
                val isAlpha = (ch in 'a'..'z') || (ch in 'A'..'Z')
                if (!isDigit) {
                    labelNumeric = false
                }
                if (!isDigit && !isAlpha && ch != '-' && ch != '_') {
                    return false
                }
            }
            if (!labelNumeric) {
                allNumericLabels = false
            }
        }

        val lastLabel = labels.last()
        val lastLabelLooksNumericOrHex = isAllDigits(lastLabel) || isHexPrefixedLabel(lastLabel)
        if (allNumericLabels || lastLabelLooksNumericOrHex) {
            // Hosts ending in a numeric or 0x-hex label (e.g. 127.1, 2130706433, 0177.0.0.1,
            // 0x7f.0.0.1) are not valid DNS names (RFC 3696) and must be strict 4-octet decimal IPv4.
            if (host.endsWith('.') || labels.size != 4) {
                return false
            }
            return isValidIpv4(trimmedTrailingDot)
        }
        return true
    }

    private fun isAllDigits(label: String): Boolean {
        if (label.isEmpty()) {
            return false
        }
        for (ch in label) {
            if (ch !in '0'..'9') {
                return false
            }
        }
        return true
    }

    private fun isHexPrefixedLabel(label: String): Boolean {
        if (label.length < 3 || label[0] != '0' || (label[1] != 'x' && label[1] != 'X')) {
            return false
        }
        for (i in 2 until label.length) {
            val ch = label[i]
            val hex = (ch in '0'..'9') || (ch in 'a'..'f') || (ch in 'A'..'F')
            if (!hex) {
                return false
            }
        }
        return true
    }

    private fun isValidIpv4(address: String): Boolean {
        val parts = address.split('.')
        if (parts.size != 4) {
            return false
        }
        for (part in parts) {
            if (part.isEmpty() || part.length > 3) {
                return false
            }
            // Reject leading zeros (e.g. 0177.0.0.1, 127.0.0.01) to prevent octal IPv4 ambiguity.
            if (part.length > 1 && part[0] == '0') {
                return false
            }
            var value = 0
            for (ch in part) {
                if (ch !in '0'..'9') {
                    return false
                }
                value = value * 10 + (ch - '0')
            }
            if (value !in 0..255) {
                return false
            }
        }
        return true
    }

    private fun isValidIpv6Literal(literal: String): Boolean {
        if (literal.isEmpty()) {
            return false
        }
        val doubleColonIndex = literal.indexOf("::")
        if (doubleColonIndex >= 0 && literal.indexOf("::", doubleColonIndex + 2) >= 0) {
            return false
        }

        val hasCompression = doubleColonIndex >= 0
        val leftStr = if (hasCompression) literal.substring(0, doubleColonIndex) else literal
        val rightStr = if (hasCompression) literal.substring(doubleColonIndex + 2) else ""

        if (!hasCompression && (literal.startsWith(':') || literal.endsWith(':'))) {
            return false
        }
        if (leftStr.startsWith(':') || leftStr.endsWith(':') || rightStr.startsWith(':') || rightStr.endsWith(':')) {
            return false
        }

        val leftGroups = if (leftStr.isEmpty()) emptyList() else leftStr.split(':')
        val rightGroups = if (rightStr.isEmpty()) emptyList() else rightStr.split(':')

        var totalGroups = 0
        fun countAndValidate(groups: List<String>, allowTrailingIpv4: Boolean): Boolean {
            for (i in groups.indices) {
                val group = groups[i]
                if (group.isEmpty()) {
                    return false
                }
                if (group.contains('.')) {
                    if (!allowTrailingIpv4 || i != groups.lastIndex || !isValidIpv4(group)) {
                        return false
                    }
                    totalGroups += 2
                } else {
                    if (group.length > 4) {
                        return false
                    }
                    for (ch in group) {
                        val hex = (ch in '0'..'9') || (ch in 'a'..'f') || (ch in 'A'..'F')
                        if (!hex) {
                            return false
                        }
                    }
                    totalGroups += 1
                }
            }
            return true
        }

        if (!countAndValidate(leftGroups, allowTrailingIpv4 = !hasCompression)) {
            return false
        }
        if (hasCompression && !countAndValidate(rightGroups, allowTrailingIpv4 = true)) {
            return false
        }

        return if (hasCompression) {
            totalGroups < 8
        } else {
            totalGroups == 8
        }
    }

    private fun validateHeaderName(name: String) {
        if (name.isEmpty()) {
            throw IllegalArgumentException("Header name must not be empty.")
        }
        for (ch in name) {
            if (!isTokenChar(ch)) {
                throw IllegalArgumentException("Invalid character in HTTP header name.")
            }
        }
    }

    private fun validateHeaderValue(name: String, value: String) {
        for (ch in value) {
            if (ch != '\t' && ch !in '\u0020'..'\u007e') {
                throw IllegalArgumentException("Invalid character in HTTP header value for '$name'.")
            }
        }
    }

    private fun isTokenChar(ch: Char): Boolean {
        return (ch in 'A'..'Z') ||
            (ch in 'a'..'z') ||
            (ch in '0'..'9') ||
            ch in "!#$%&'*+-.^_`|~"
    }
}
