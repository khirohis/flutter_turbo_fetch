package io.github.khirohis.flutter_turbo_fetch

/**
 * Shared response verification and Pigeon text sanitization utilities for Android engines.
 */
internal object TurboResponseUtils {
    private const val REPLACEMENT_CHAR = '\uFFFD'

    /**
     * Returns `true` when Stage 1 (`Content-Length`) pre-check must be skipped because the
     * response carries no message body (`HEAD`, `1xx`, `204`, `304`).
     *
     * Callers are expected to invoke this only on final responses; intermediate redirect and
     * `401`/`407` authentication responses are excluded by the caller's execution lifecycle.
     */
    fun shouldSkipContentLengthPreCheck(requestMethod: String, statusCode: Int): Boolean {
        return requestMethod.equals("HEAD", ignoreCase = true) ||
            statusCode in 100..199 ||
            statusCode == 204 ||
            statusCode == 304
    }

    /**
     * Strictly parses all `Content-Length` header values for Stage 1 pre-check.
     *
     * Returns `null` when absent, non-numeric, negative, comma-separated, overflowing `Long`,
     * or when multiple header entries disagree — causing callers to fall back to Stage 2 actual
     * byte counting.
     */
    fun parseStrictContentLength(values: List<String>): Long? {
        if (values.isEmpty()) {
            return null
        }
        var agreedLength: Long? = null
        for (raw in values) {
            val parsed = parseSingleNonNegativeLong(raw) ?: return null
            if (agreedLength == null) {
                agreedLength = parsed
            } else if (agreedLength != parsed) {
                return null
            }
        }
        return agreedLength
    }

    private fun parseSingleNonNegativeLong(raw: String): Long? {
        val trimmed = raw.trim()
        if (trimmed.isEmpty()) {
            return null
        }
        for (ch in trimmed) {
            if (ch !in '0'..'9') {
                return null
            }
        }
        return trimmed.toLongOrNull()
    }

    fun formatMaxResponseBytesExceededMessage(
        maxBytes: Long,
        observedBytes: Long,
        isDeclaredContentLength: Boolean
    ): String {
        return if (isDeclaredContentLength) {
            "Response body exceeded maxResponseBytes limit ($maxBytes bytes, contentLength: $observedBytes bytes)"
        } else {
            "Response body exceeded maxResponseBytes limit ($maxBytes bytes, observed: $observedBytes bytes)"
        }
    }

    /**
     * Ensures text returned over the Pigeon channel contains no embedded NUL (`\u0000`) and no
     * lone UTF-16 surrogates, replacing invalid code units with U+FFFD.
     *
     * Fast-path allocates nothing for valid strings.
     */
    fun sanitizePigeonText(value: String): String {
        val len = value.length
        var firstInvalid = -1
        var i = 0
        while (i < len) {
            val ch = value[i]
            if (ch == '\u0000') {
                firstInvalid = i
                break
            }
            if (ch.isHighSurrogate()) {
                if (i + 1 < len && value[i + 1].isLowSurrogate()) {
                    i += 2
                    continue
                }
                firstInvalid = i
                break
            }
            if (ch.isLowSurrogate()) {
                firstInvalid = i
                break
            }
            i += 1
        }
        if (firstInvalid < 0) {
            return value
        }

        val sb = StringBuilder(len)
        sb.append(value, 0, firstInvalid)
        i = firstInvalid
        while (i < len) {
            val ch = value[i]
            when {
                ch == '\u0000' -> {
                    sb.append(REPLACEMENT_CHAR)
                    i += 1
                }
                ch.isHighSurrogate() -> {
                    if (i + 1 < len && value[i + 1].isLowSurrogate()) {
                        sb.append(ch)
                        sb.append(value[i + 1])
                        i += 2
                    } else {
                        sb.append(REPLACEMENT_CHAR)
                        i += 1
                    }
                }
                ch.isLowSurrogate() -> {
                    sb.append(REPLACEMENT_CHAR)
                    i += 1
                }
                else -> {
                    sb.append(ch)
                    i += 1
                }
            }
        }
        return sb.toString()
    }
}
