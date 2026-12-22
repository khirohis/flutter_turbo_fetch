package io.github.khirohis.flutter_turbo_fetch

internal data class ValidatedCronetRequest(
    val url: String,
    val method: String,
    val headers: List<Pair<String, String>>,
    val body: ByteArray?
)

/**
 * Cronet-specific pre-flight validator built on top of [TurboHttpRequestValidator],
 * adding Cronet's mandatory `Content-Type` requirement for non-empty request bodies.
 */
internal object CronetRequestValidator {
    fun validateAndNormalize(request: TurboHttpRequest): ValidatedCronetRequest {
        val base = TurboHttpRequestValidator.validateAndNormalize(request)

        var hasNonBlankContentType = false
        for ((key, value) in base.headers) {
            if (key.equals("content-type", ignoreCase = true) && value.isNotBlank()) {
                hasNonBlankContentType = true
                break
            }
        }

        val rawBody = base.body
        val nonEmptyBody = if (rawBody != null && rawBody.isNotEmpty()) {
            if (!hasNonBlankContentType) {
                throw IllegalArgumentException(
                    "Non-empty request body requires a Content-Type header when using the Android Cronet engine."
                )
            }
            rawBody
        } else {
            null
        }

        return ValidatedCronetRequest(
            url = base.url,
            method = base.method,
            headers = base.headers,
            body = nonEmptyBody
        )
    }

    fun isAllowedHttpUrl(url: String): Boolean =
        TurboHttpRequestValidator.isAllowedRedirectHttpUrl(url)
}
