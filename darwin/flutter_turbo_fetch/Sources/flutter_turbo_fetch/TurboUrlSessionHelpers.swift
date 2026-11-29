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
  private static let defaultTimeoutIntervalMs: Int64 = 60_000
  private static let asciiSpaceSet = CharacterSet(charactersIn: " ")

  /// Validates and builds a `URLRequest` along with the normalized HTTP method and whether a
  /// non-empty request body will be transmitted.
  static func buildUrlRequest(
    from request: TurboHttpRequest
  ) throws -> (urlRequest: URLRequest, normalizedMethod: String, hasRequestBody: Bool) {
    let normalizedMethod = try normalizeAndValidateHttpMethod(request.method)
    let url = try validateAndBuildUrl(request.url)

    var urlRequest = URLRequest(url: url)
    urlRequest.httpMethod = normalizedMethod

    // Only extend URLRequest.timeoutInterval when an explicit positive timeout exceeds the OS default (60s).
    // Never shorten it below the OS default, so unset phases (e.g. connectTimeoutMs only) are not aborted early.
    var maxTimeoutMs: Int64 = 0
    if let v = request.connectTimeoutMs, v > maxTimeoutMs { maxTimeoutMs = v }
    if let v = request.sendTimeoutMs, v > maxTimeoutMs { maxTimeoutMs = v }
    if let v = request.receiveTimeoutMs, v > maxTimeoutMs { maxTimeoutMs = v }
    if maxTimeoutMs > defaultTimeoutIntervalMs {
      urlRequest.timeoutInterval = TimeInterval(maxTimeoutMs) / 1000.0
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
    guard let scheme = url?.scheme else {
      return false
    }
    return isHttpOrHttpsScheme(scheme)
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
      let rawKeyStr = (rawKey as? String) ?? String(describing: rawKey)
      let key = asciiLowercased(rawKeyStr)
      let value = (rawValue as? String) ?? String(describing: rawValue)
      if var existingList = headersMap.updateValue([value], forKey: key) as? [String] {
        existingList.append(value)
        headersMap[key] = existingList
      }
    }

    let bodyData = FlutterStandardTypedData(bytes: data ?? Data())
    let statusCode = Int64(httpResponse.statusCode)
    let statusMessage = reasonPhrase(for: httpResponse.statusCode)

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
  // Validation & Normalization Helpers
  // ---------------------------------------------------------------------------

  private static func normalizeAndValidateHttpMethod(_ rawMethod: String) throws -> String {
    switch rawMethod {
    case "GET", "POST", "PUT", "DELETE", "PATCH", "HEAD", "OPTIONS":
      return rawMethod
    default:
      break
    }

    guard !rawMethod.utf8.contains(where: { $0 < 0x20 || $0 == 0x7F }) else {
      throw TurboRequestBuildError.invalidParameter("Invalid HTTP method: '\(rawMethod)'.")
    }
    let trimmed = rawMethod.trimmingCharacters(in: asciiSpaceSet)
    guard !trimmed.isEmpty, trimmed.utf8.allSatisfy(isHttpTokenByte) else {
      throw TurboRequestBuildError.invalidParameter("Invalid HTTP method: '\(rawMethod)'.")
    }
    return trimmed.uppercased()
  }

  private static func validateAndBuildUrl(_ rawUrl: String) throws -> URL {
    guard !rawUrl.isEmpty,
          !containsControlOrSpaceCharacters(rawUrl),
          let components = URLComponents(string: rawUrl),
          let scheme = components.scheme,
          isHttpOrHttpsScheme(scheme),
          let host = components.host,
          !host.isEmpty,
          let url = components.url
    else {
      throw TurboRequestBuildError.invalidParameter("Invalid request URL: \(rawUrl)")
    }

    if let port = components.port {
      guard (1...65535).contains(port) else {
        throw TurboRequestBuildError.invalidParameter("Invalid request URL: \(rawUrl)")
      }
    } else if hasEmptyPortDelimiter(in: rawUrl, hostRange: components.rangeOfHost) {
      throw TurboRequestBuildError.invalidParameter("Invalid request URL: \(rawUrl)")
    }

    return url
  }

  private static func hasEmptyPortDelimiter(
    in rawUrl: String,
    hostRange: Range<String.Index>?
  ) -> Bool {
    guard let hostRange = hostRange else { return false }
    var cursor = hostRange.upperBound
    if cursor < rawUrl.endIndex && rawUrl[cursor] == "]" {
      cursor = rawUrl.index(after: cursor)
    }
    return cursor < rawUrl.endIndex && rawUrl[cursor] == ":"
  }

  @inline(__always)
  private static func isHttpTokenByte(_ byte: UInt8) -> Bool {
    if byte <= 0x20 || byte >= 0x7F {
      return false
    }
    // Reject RFC 9110 delimiters: ()<>@,;:\"/[]?={}
    switch byte {
    case 0x22, // "
         0x28, // (
         0x29, // )
         0x2C, // ,
         0x2F, // /
         0x3A, // :
         0x3B, // ;
         0x3C, // <
         0x3D, // =
         0x3E, // >
         0x3F, // ?
         0x40, // @
         0x5B, // [
         0x5C, // \
         0x5D, // ]
         0x7B, // {
         0x7D: // }
      return false
    default:
      return true
    }
  }

  private static func isHttpOrHttpsScheme(_ scheme: String) -> Bool {
    return scheme.caseInsensitiveCompare("http") == .orderedSame
      || scheme.caseInsensitiveCompare("https") == .orderedSame
  }

  @inline(__always)
  private static func containsControlOrSpaceCharacters(_ text: String) -> Bool {
    return text.utf8.contains { $0 <= 0x20 || $0 == 0x7F }
  }

  @inline(__always)
  private static func isValidHeaderName(_ name: String) -> Bool {
    return !name.utf8.isEmpty && name.utf8.allSatisfy(isHttpTokenByte)
  }

  @inline(__always)
  private static func isValidHeaderValue(_ value: String) -> Bool {
    return value.utf8.allSatisfy { ($0 >= 0x20 || $0 == 0x09) && $0 != 0x7F }
  }

  private static func asciiLowercased(_ text: String) -> String {
    guard text.utf8.contains(where: { $0 >= 0x41 && $0 <= 0x5A }) else {
      return text
    }
    var bytes = Array(text.utf8)
    for i in 0..<bytes.count {
      let byte = bytes[i]
      if byte >= 0x41 && byte <= 0x5A {
        bytes[i] = byte | 0x20
      }
    }
    return String(decoding: bytes, as: UTF8.self)
  }

  private static func reasonPhrase(for statusCode: Int) -> String {
    switch statusCode {
    case 200: return "OK"
    case 201: return "Created"
    case 202: return "Accepted"
    case 204: return "No Content"
    case 206: return "Partial Content"
    case 301: return "Moved Permanently"
    case 302: return "Found"
    case 303: return "See Other"
    case 304: return "Not Modified"
    case 307: return "Temporary Redirect"
    case 308: return "Permanent Redirect"
    case 400: return "Bad Request"
    case 401: return "Unauthorized"
    case 403: return "Forbidden"
    case 404: return "Not Found"
    case 405: return "Method Not Allowed"
    case 408: return "Request Timeout"
    case 409: return "Conflict"
    case 410: return "Gone"
    case 413: return "Payload Too Large"
    case 415: return "Unsupported Media Type"
    case 422: return "Unprocessable Entity"
    case 429: return "Too Many Requests"
    case 500: return "Internal Server Error"
    case 501: return "Not Implemented"
    case 502: return "Bad Gateway"
    case 503: return "Service Unavailable"
    case 504: return "Gateway Timeout"
    default:
      return HTTPURLResponse.localizedString(forStatusCode: statusCode)
    }
  }
}
