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
  // Hot-Path Validation & Normalization Helpers
  // ---------------------------------------------------------------------------

  private static func normalizeAndValidateHttpMethod(_ rawMethod: String) throws -> String {
    switch rawMethod {
    case "GET", "POST", "PUT", "DELETE", "PATCH", "HEAD", "OPTIONS":
      return rawMethod
    default:
      break
    }

    let utf8 = rawMethod.utf8
    guard !utf8.isEmpty else {
      throw TurboRequestBuildError.invalidParameter("Invalid HTTP method: '\(rawMethod)'.")
    }

    // Reject control characters anywhere before trimming ASCII spaces.
    for byte in utf8 {
      if byte < 0x20 || byte == 0x7F {
        throw TurboRequestBuildError.invalidParameter("Invalid HTTP method: '\(rawMethod)'.")
      }
    }

    var start = utf8.startIndex
    var end = utf8.endIndex
    while start < end && utf8[start] == 0x20 {
      utf8.formIndex(after: &start)
    }
    while end > start {
      let prev = utf8.index(before: end)
      if utf8[prev] == 0x20 {
        end = prev
      } else {
        break
      }
    }

    guard start < end else {
      throw TurboRequestBuildError.invalidParameter("Invalid HTTP method: '\(rawMethod)'.")
    }

    var hasLowercase = false
    var idx = start
    while idx < end {
      let byte = utf8[idx]
      if !isHttpTokenByte(byte) {
        throw TurboRequestBuildError.invalidParameter("Invalid HTTP method: '\(rawMethod)'.")
      }
      if byte >= 0x61 && byte <= 0x7A {
        hasLowercase = true
      }
      utf8.formIndex(after: &idx)
    }

    if !hasLowercase && start == utf8.startIndex && end == utf8.endIndex {
      return rawMethod
    }

    var normalizedBytes: [UInt8] = []
    normalizedBytes.reserveCapacity(utf8.distance(from: start, to: end))
    idx = start
    while idx < end {
      let byte = utf8[idx]
      normalizedBytes.append((byte >= 0x61 && byte <= 0x7A) ? (byte & ~0x20) : byte)
      utf8.formIndex(after: &idx)
    }
    return String(decoding: normalizedBytes, as: UTF8.self)
  }

  private static func validateAndBuildUrl(_ rawUrl: String) throws -> URL {
    guard !rawUrl.isEmpty,
          !containsControlOrSpaceCharacters(rawUrl),
          hasValidAuthorityPort(rawUrl)
    else {
      throw TurboRequestBuildError.invalidParameter("Invalid request URL: \(rawUrl)")
    }

    let parsedUrl: URL?
    if #available(iOS 17.0, macOS 14.0, *) {
      parsedUrl = URL(string: rawUrl, encodingInvalidCharacters: false)
    } else {
      parsedUrl = URL(string: rawUrl)
    }

    guard let url = parsedUrl,
          let scheme = url.scheme,
          isHttpOrHttpsScheme(scheme),
          let host = url.host,
          !host.isEmpty
    else {
      throw TurboRequestBuildError.invalidParameter("Invalid request URL: \(rawUrl)")
    }
    return url
  }

  /// Validates that any explicit `:port` in the URL authority is a valid TCP port (1...65535)
  /// and that bracketed IPv6 literals are well-formed.
  private static func hasValidAuthorityPort(_ rawUrl: String) -> Bool {
    let utf8 = rawUrl.utf8
    // Find "://"
    var idx = utf8.startIndex
    var schemeEnd: String.UTF8View.Index?
    while idx < utf8.endIndex {
      if utf8[idx] == 0x3A { // ':'
        let next1 = utf8.index(after: idx)
        if next1 < utf8.endIndex && utf8[next1] == 0x2F { // '/'
          let next2 = utf8.index(after: next1)
          if next2 < utf8.endIndex && utf8[next2] == 0x2F { // '/'
            schemeEnd = utf8.index(after: next2)
            break
          }
        }
        return false
      }
      utf8.formIndex(after: &idx)
    }

    guard let authorityStart = schemeEnd, authorityStart < utf8.endIndex else {
      return false
    }

    var authorityEnd = authorityStart
    while authorityEnd < utf8.endIndex {
      let b = utf8[authorityEnd]
      if b == 0x2F || b == 0x3F || b == 0x23 { // '/', '?', '#'
        break
      }
      utf8.formIndex(after: &authorityEnd)
    }
    guard authorityStart < authorityEnd else {
      return false
    }

    // Strip optional userinfo ("user:pass@") using the last '@' inside authority.
    var hostStart = authorityStart
    var scan = authorityStart
    while scan < authorityEnd {
      if utf8[scan] == 0x40 { // '@'
        hostStart = utf8.index(after: scan)
      }
      utf8.formIndex(after: &scan)
    }
    guard hostStart < authorityEnd else {
      return false
    }

    var portStart: String.UTF8View.Index?
    if utf8[hostStart] == 0x5B { // '[' IPv6 literal
      var bracketEnd: String.UTF8View.Index?
      var cursor = utf8.index(after: hostStart)
      while cursor < authorityEnd {
        if utf8[cursor] == 0x5D { // ']'
          bracketEnd = cursor
          break
        }
        utf8.formIndex(after: &cursor)
      }
      guard let closeBracket = bracketEnd else {
        return false
      }
      let afterBracket = utf8.index(after: closeBracket)
      if afterBracket == authorityEnd {
        return true
      }
      guard utf8[afterBracket] == 0x3A else { // ':'
        return false
      }
      portStart = utf8.index(after: afterBracket)
    } else {
      var cursor = hostStart
      while cursor < authorityEnd {
        if utf8[cursor] == 0x3A { // ':'
          if portStart != nil {
            return false // Multiple colons outside IPv6 brackets
          }
          portStart = utf8.index(after: cursor)
        }
        utf8.formIndex(after: &cursor)
      }
    }

    guard let pStart = portStart else {
      return true
    }
    guard pStart < authorityEnd else {
      return false // Empty port after ':'
    }

    var portValue = 0
    var digitCount = 0
    var pCursor = pStart
    while pCursor < authorityEnd {
      let b = utf8[pCursor]
      guard b >= 0x30 && b <= 0x39 else { // '0'...'9'
        return false
      }
      digitCount += 1
      if digitCount > 5 {
        return false
      }
      portValue = portValue * 10 + Int(b - 0x30)
      utf8.formIndex(after: &pCursor)
    }
    return portValue >= 1 && portValue <= 65535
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
    let utf8 = scheme.utf8
    let count = utf8.count
    guard count == 4 || count == 5 else {
      return false
    }
    var idx = utf8.startIndex
    let b0 = utf8[idx] | 0x20
    utf8.formIndex(after: &idx)
    let b1 = utf8[idx] | 0x20
    utf8.formIndex(after: &idx)
    let b2 = utf8[idx] | 0x20
    utf8.formIndex(after: &idx)
    let b3 = utf8[idx] | 0x20
    guard b0 == 0x68 && b1 == 0x74 && b2 == 0x74 && b3 == 0x70 else {
      return false
    }
    if count == 4 {
      return true
    }
    utf8.formIndex(after: &idx)
    return (utf8[idx] | 0x20) == 0x73
  }

  @inline(__always)
  private static func containsControlOrSpaceCharacters(_ text: String) -> Bool {
    for byte in text.utf8 {
      if byte <= 0x20 || byte == 0x7F {
        return true
      }
    }
    return false
  }

  @inline(__always)
  private static func isValidHeaderName(_ name: String) -> Bool {
    let utf8 = name.utf8
    guard !utf8.isEmpty else {
      return false
    }
    for byte in utf8 {
      if byte <= 0x20 || byte == 0x3A || byte >= 0x7F {
        return false
      }
    }
    return true
  }

  @inline(__always)
  private static func isValidHeaderValue(_ value: String) -> Bool {
    for byte in value.utf8 {
      if (byte < 0x20 && byte != 0x09) || byte == 0x7F {
        return false
      }
    }
    return true
  }

  private static func asciiLowercased(_ text: String) -> String {
    var hasUppercaseAscii = false
    for byte in text.utf8 {
      if byte >= 0x41 && byte <= 0x5A {
        hasUppercaseAscii = true
        break
      }
    }
    guard hasUppercaseAscii else {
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
