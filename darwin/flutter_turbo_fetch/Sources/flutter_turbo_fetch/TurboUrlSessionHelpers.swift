#if os(iOS)
  import Flutter
#elseif os(macOS)
  import FlutterMacOS
#else
  #error("Unsupported platform.")
#endif
import Foundation

/// Validation error thrown when constructing a `URLRequest` from a `TurboHttpRequest`.
internal enum TurboRequestBuildError: Error, Equatable {
  case invalidParameter(String)
}

/// Pure helpers for Darwin URLSession request validation/building, response verification/building,
/// redirect scheme filtering, and error classification.
internal enum TurboUrlSessionHelpers {
  static let defaultTimeoutInterval: TimeInterval = 60.0

  private static let httpMethodDelimiters: Set<UInt32> = Set(
    "()<>@,;:\\\"/[]?={}".unicodeScalars.map { $0.value }
  )

  /// Validates and builds a `URLRequest` along with the normalized HTTP method and whether a
  /// non-empty request body will be transmitted.
  static func buildUrlRequest(
    from request: TurboHttpRequest
  ) throws -> (urlRequest: URLRequest, normalizedMethod: String, hasRequestBody: Bool) {
    guard !containsControlCharacters(request.method) else {
      throw TurboRequestBuildError.invalidParameter("Invalid HTTP method: '\(request.method)'.")
    }
    let normalizedMethod = request.method
      .trimmingCharacters(in: CharacterSet(charactersIn: " "))
      .uppercased()
    guard isValidHttpMethod(normalizedMethod) else {
      throw TurboRequestBuildError.invalidParameter("Invalid HTTP method: '\(request.method)'.")
    }

    guard !request.url.isEmpty,
          !containsControlCharacters(request.url),
          let components = URLComponents(string: request.url),
          let scheme = components.scheme?.lowercased(),
          scheme == "http" || scheme == "https",
          let host = components.host,
          !host.isEmpty,
          let url = components.url
    else {
      throw TurboRequestBuildError.invalidParameter("Invalid request URL: \(request.url)")
    }

    var urlRequest = URLRequest(url: url)
    urlRequest.httpMethod = normalizedMethod

    // Only extend URLRequest.timeoutInterval when an explicit positive timeout exceeds the OS default (60s).
    // Never shorten it below the OS default, so unset phases (e.g. connectTimeoutMs only) are not aborted early.
    let positiveTimeoutsMs = [
      request.connectTimeoutMs,
      request.sendTimeoutMs,
      request.receiveTimeoutMs,
    ].compactMap { $0 }.filter { $0 > 0 }

    if let maxTimeoutMs = positiveTimeoutsMs.max() {
      let maxTimeoutSeconds = TimeInterval(maxTimeoutMs) / 1000.0
      if maxTimeoutSeconds > defaultTimeoutInterval {
        urlRequest.timeoutInterval = maxTimeoutSeconds
      }
    }

    for (rawKey, rawValue) in request.headers {
      guard let key = rawKey, let value = rawValue else { continue }
      guard isValidHeaderName(key) && isValidHeaderValue(value) else {
        throw TurboRequestBuildError.invalidParameter("Invalid characters in request header.")
      }
      urlRequest.addValue(value, forHTTPHeaderField: key)
    }

    let hasRequestBody: Bool
    if normalizedMethod != "GET" && normalizedMethod != "HEAD", let bodyTypedData = request.body {
      urlRequest.httpBody = bodyTypedData.data
      hasRequestBody = !bodyTypedData.data.isEmpty
    } else {
      hasRequestBody = false
    }

    return (urlRequest, normalizedMethod, hasRequestBody)
  }

  /// Returns `true` only when the redirect target URL uses an `http` or `https` scheme.
  static func isAllowedRedirectScheme(_ url: URL?) -> Bool {
    guard let scheme = url?.scheme?.lowercased() else {
      return false
    }
    return scheme == "http" || scheme == "https"
  }

  /// Validates response size against `maxResponseBytes` (two-stage check) and maps `HTTPURLResponse`
  /// and raw `Data` into a `TurboHttpResponse`.
  static func buildResponse(
    httpResponse: HTTPURLResponse,
    data: Data?,
    requestMethod: String,
    maxResponseBytes: Int64?
  ) -> TurboHttpResponse {
    if let maxBytes = maxResponseBytes {
      let safeMaxBytes = max(0, maxBytes)
      // HEAD responses carry Content-Length metadata for the GET representation but no response body.
      if requestMethod != "HEAD" {
        let expectedLength = httpResponse.expectedContentLength
        if expectedLength > 0 && expectedLength > safeMaxBytes {
          return TurboHttpResponse(
            errorCode: "maxResponseBytesExceeded",
            errorMessage:
              "Response body exceeded maxResponseBytes limit (\(safeMaxBytes) bytes, contentLength: \(expectedLength))"
          )
        }
      }

      let actualBytes = Int64(data?.count ?? 0)
      if actualBytes > safeMaxBytes {
        return TurboHttpResponse(
          errorCode: "maxResponseBytesExceeded",
          errorMessage:
            "Response body exceeded maxResponseBytes limit (\(safeMaxBytes) bytes, actual: \(actualBytes) bytes)"
        )
      }
    }

    let rawHeaders = httpResponse.allHeaderFields
    var headersMap: [String?: Any?] = Dictionary(minimumCapacity: rawHeaders.count)
    for (rawKey, rawValue) in rawHeaders {
      let key = String(describing: rawKey).lowercased()
      let value = String(describing: rawValue)
      if var existingList = headersMap[key] as? [String] {
        existingList.append(value)
        headersMap[key] = existingList
      } else {
        headersMap[key] = [value]
      }
    }

    let bodyData = FlutterStandardTypedData(bytes: data ?? Data())
    let statusCode = Int64(httpResponse.statusCode)
    let statusMessage = HTTPURLResponse.localizedString(forStatusCode: httpResponse.statusCode)

    return TurboHttpResponse(
      statusCode: statusCode,
      statusMessage: statusMessage,
      headers: headersMap,
      body: bodyData
    )
  }

  /// Maps Darwin `Error` / `NSURLError` and phase timer snapshots to the cross-platform error taxonomy.
  static func classifyError(
    _ error: Error,
    task: URLSessionTask?,
    context: TurboTaskContextSnapshot?,
    request: TurboHttpRequest
  ) -> (code: String, message: String) {
    if let timedOutCode = context?.timedOutErrorCode {
      if let timeoutMs = context?.timedOutTimeoutMs {
        return (timedOutCode, "Request timed out (\(timedOutCode) after \(timeoutMs)ms).")
      }
      return (timedOutCode, "Request timed out (\(timedOutCode)).")
    }

    let nsError = error as NSError
    if nsError.domain == NSURLErrorDomain {
      switch nsError.code {
      case NSURLErrorCancelled:
        return ("cancel", nsError.localizedDescription)
      case NSURLErrorTimedOut:
        let sentBytes = task?.countOfBytesSent ?? 0
        let receivedBytes = task?.countOfBytesReceived ?? 0
        if sentBytes == 0
          && receivedBytes == 0
          && task?.response == nil
          && (request.connectTimeoutMs ?? 0) > 0
        {
          return ("connectionTimeout", nsError.localizedDescription)
        }
        if let ctx = context,
           ctx.hasRequestBody && !ctx.isBodySendCompleted && (request.sendTimeoutMs ?? 0) > 0
        {
          return ("sendTimeout", nsError.localizedDescription)
        }
        return ("receiveTimeout", nsError.localizedDescription)
      case NSURLErrorServerCertificateHasBadDate,
           NSURLErrorServerCertificateUntrusted,
           NSURLErrorServerCertificateHasUnknownRoot,
           NSURLErrorServerCertificateNotYetValid,
           NSURLErrorClientCertificateRejected,
           NSURLErrorClientCertificateRequired,
           NSURLErrorSecureConnectionFailed:
        return ("badCertificate", nsError.localizedDescription)
      case NSURLErrorNotConnectedToInternet,
           NSURLErrorCannotFindHost,
           NSURLErrorCannotConnectToHost,
           NSURLErrorNetworkConnectionLost,
           NSURLErrorDNSLookupFailed,
           NSURLErrorHTTPTooManyRedirects,
           NSURLErrorResourceUnavailable,
           NSURLErrorRedirectToNonExistentLocation,
           NSURLErrorInternationalRoamingOff,
           NSURLErrorCallIsActive,
           NSURLErrorDataNotAllowed,
           NSURLErrorBadURL,
           NSURLErrorUnsupportedURL:
        return ("connectionError", nsError.localizedDescription)
      default:
        return ("unknown", nsError.localizedDescription)
      }
    }
    return ("unknown", error.localizedDescription)
  }

  // ---------------------------------------------------------------------------
  // RFC Validation Helpers
  // ---------------------------------------------------------------------------

  private static func isValidHttpMethod(_ method: String) -> Bool {
    guard !method.isEmpty else {
      return false
    }
    for scalar in method.unicodeScalars {
      let v = scalar.value
      if v <= 0x20 || v >= 0x7F || httpMethodDelimiters.contains(v) {
        return false
      }
    }
    return true
  }

  private static func containsControlCharacters(_ text: String) -> Bool {
    for scalar in text.unicodeScalars {
      let v = scalar.value
      if v < 0x20 || v == 0x7F {
        return true
      }
    }
    return false
  }

  private static func isValidHeaderName(_ name: String) -> Bool {
    guard !name.isEmpty else {
      return false
    }
    for scalar in name.unicodeScalars {
      let v = scalar.value
      if v <= 0x20 || v == 0x3A || v >= 0x7F {
        return false
      }
    }
    return true
  }

  private static func isValidHeaderValue(_ value: String) -> Bool {
    for scalar in value.unicodeScalars {
      let v = scalar.value
      if (v < 0x20 && v != 0x09) || v == 0x7F {
        return false
      }
    }
    return true
  }
}
