#if os(iOS)
  import Flutter
#elseif os(macOS)
  import FlutterMacOS
#else
  #error("Unsupported platform.")
#endif
import Darwin
import Foundation

/// Validation error thrown when constructing a `URLRequest` from a `TurboHttpRequest`.
internal enum TurboRequestBuildError: Error, Equatable {
  case invalidParameter(String)
}

/// Pure helpers for Darwin URLSession request validation/building, response verification/building,
/// redirect scheme filtering, string sanitization, and error classification.
internal enum TurboUrlSessionHelpers {
  static let defaultTimeoutInterval: TimeInterval = 60.0
  private static let maxTimeoutDelayMs: Int64 = Int64(Int32.max)

  /// Validates and builds a `URLRequest` along with the normalized HTTP method and whether a
  /// non-empty request body will be transmitted.
  static func buildUrlRequest(
    from request: TurboHttpRequest,
    baseTimeoutInterval: TimeInterval = defaultTimeoutInterval
  ) throws -> (urlRequest: URLRequest, normalizedMethod: String, hasRequestBody: Bool) {
    guard !request.requestId.isEmpty else {
      throw TurboRequestBuildError.invalidParameter("Request ID must not be empty.")
    }

    let normalizedMethod = try normalizeAndValidateHttpMethod(request.method)
    let url = try validateAndBuildUrl(request.url)

    var urlRequest = URLRequest(url: url)
    urlRequest.httpMethod = normalizedMethod
    urlRequest.timeoutInterval = resolvedTimeoutInterval(
      request: request,
      sessionTimeoutInterval: baseTimeoutInterval
    )

    for (rawKey, rawValue) in request.headers {
      guard let key = rawKey, let value = rawValue else { continue }
      guard isValidHeaderName(key) && isValidHeaderValue(value) else {
        throw TurboRequestBuildError.invalidParameter("Invalid characters in request header.")
      }
      urlRequest.addValue(value, forHTTPHeaderField: key)
    }

    let bodyData = request.body?.data
    let hasNonEmptyBody = !(bodyData?.isEmpty ?? true)
    let hasRequestBody: Bool
    if normalizedMethod == "GET" || normalizedMethod == "HEAD" {
      if hasNonEmptyBody {
        throw TurboRequestBuildError.invalidParameter(
          "\(normalizedMethod) requests must not include a non-empty request body."
        )
      }
      hasRequestBody = false
    } else if let bodyData = bodyData {
      urlRequest.httpBody = bodyData
      hasRequestBody = !bodyData.isEmpty
    } else {
      hasRequestBody = false
    }

    return (urlRequest, normalizedMethod, hasRequestBody)
  }

  /// Resolves `URLRequest.timeoutInterval` by inheriting `sessionTimeoutInterval` (default 60s,
  /// including custom `URLSessionConfiguration.timeoutIntervalForRequest`) and extending it only
  /// when an explicitly specified positive timeout exceeds that baseline.
  static func resolvedTimeoutInterval(
    request: TurboHttpRequest,
    sessionTimeoutInterval: TimeInterval
  ) -> TimeInterval {
    let baseline =
      (sessionTimeoutInterval.isFinite && sessionTimeoutInterval > 0)
      ? sessionTimeoutInterval
      : defaultTimeoutInterval

    var maxTimeoutMs: Int64 = 0
    if let v = request.connectTimeoutMs, v > maxTimeoutMs { maxTimeoutMs = v }
    if let v = request.sendTimeoutMs, v > maxTimeoutMs { maxTimeoutMs = v }
    if let v = request.receiveTimeoutMs, v > maxTimeoutMs { maxTimeoutMs = v }

    if maxTimeoutMs > 0 {
      let clampedMs = min(maxTimeoutMs, maxTimeoutDelayMs)
      let requestedSeconds = TimeInterval(clampedMs) / 1000.0
      if requestedSeconds > baseline {
        return requestedSeconds
      }
    }
    return baseline
  }

  /// Returns `true` only when the redirect target URL uses an `http` or `https` scheme.
  static func isAllowedRedirectScheme(_ url: URL?) -> Bool {
    guard let scheme = url?.scheme else {
      return false
    }
    return isHttpOrHttpsScheme(scheme)
  }

  /// Validates response size against `maxResponseBytes` (two-stage check) and maps `HTTPURLResponse`
  /// and raw `Data` into a sanitized `TurboHttpResponse`.
  static func buildResponse(
    httpResponse: HTTPURLResponse,
    data: Data?,
    requestMethod: String,
    maxResponseBytes: Int64?
  ) -> TurboHttpResponse {
    if let maxBytes = maxResponseBytes {
      let safeMaxBytes = max(0, maxBytes)
      let statusCode = httpResponse.statusCode
      let isStage1Excluded =
        requestMethod == "HEAD"
        || (100...199).contains(statusCode)
        || statusCode == 204
        || statusCode == 304
        || statusCode == 401
        || statusCode == 407

      if !isStage1Excluded,
         let declaredLength = parseDeclaredContentLength(from: httpResponse.allHeaderFields),
         declaredLength > 0 && declaredLength > safeMaxBytes
      {
        return TurboHttpResponse(
          errorCode: "maxResponseBytesExceeded",
          errorMessage:
            "Response body exceeded maxResponseBytes limit (\(safeMaxBytes) bytes, contentLength: \(declaredLength))"
        )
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
      let key = asciiLowercased(sanitizeString(rawKeyStr))
      let rawValueStr = (rawValue as? String) ?? String(describing: rawValue)
      let value = sanitizeString(rawValueStr)
      if var existingList = headersMap.updateValue([value], forKey: key) as? [String] {
        existingList.append(value)
        headersMap[key] = existingList
      }
    }

    let bodyData = FlutterStandardTypedData(bytes: data ?? Data())
    let statusCode = Int64(httpResponse.statusCode)
    let statusMessage = sanitizeString(reasonPhrase(for: httpResponse.statusCode))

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

    if context?.isCancelled == true {
      return ("cancel", "Request was cancelled.")
    }

    let nsError = error as NSError
    if nsError.domain == NSURLErrorDomain {
      let safeMessage = sanitizeString(nsError.localizedDescription)
      switch nsError.code {
      case NSURLErrorCancelled:
        return ("cancel", safeMessage)
      case NSURLErrorTimedOut:
        let established = context?.didEstablishConnection ?? false
        let hopIdle: Bool
        if let task = task {
          if let ctx = context {
            hopIdle = ctx.isTaskIdleForCurrentHop(task)
          } else {
            hopIdle =
              task.countOfBytesSent == 0
              && task.countOfBytesReceived == 0
              && task.response == nil
          }
        } else {
          hopIdle = true
        }
        if !established && hopIdle && (request.connectTimeoutMs ?? 0) > 0 {
          return ("connectionTimeout", safeMessage)
        }
        if let ctx = context,
           ctx.hasRequestBody && !ctx.isBodySendCompleted && (request.sendTimeoutMs ?? 0) > 0
        {
          return ("sendTimeout", safeMessage)
        }
        return ("receiveTimeout", safeMessage)
      case NSURLErrorServerCertificateHasBadDate,
           NSURLErrorServerCertificateUntrusted,
           NSURLErrorServerCertificateHasUnknownRoot,
           NSURLErrorServerCertificateNotYetValid,
           NSURLErrorClientCertificateRejected,
           NSURLErrorClientCertificateRequired,
           NSURLErrorSecureConnectionFailed:
        return ("badCertificate", safeMessage)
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
           NSURLErrorUnsupportedURL,
           NSURLErrorBadServerResponse,
           NSURLErrorZeroByteResource,
           NSURLErrorCannotDecodeRawData,
           NSURLErrorCannotDecodeContentData,
           NSURLErrorCannotParseResponse,
           NSURLErrorAppTransportSecurityRequiresSecureConnection,
           NSURLErrorRequestBodyStreamExhausted:
        return ("connectionError", safeMessage)
      default:
        return ("unknown", safeMessage)
      }
    }
    return ("unknown", sanitizeString(error.localizedDescription))
  }

  /// Replaces embedded NUL (`U+0000`) and lone UTF-16 surrogates with `U+FFFD` so returned
  /// strings are always valid NUL-free UTF-8 across the Pigeon channel.
  static func sanitizeString(_ text: String) -> String {
    var needsSanitization = false
    for unit in text.utf16 {
      if unit == 0x0000 || (unit >= 0xD800 && unit <= 0xDFFF) {
        needsSanitization = true
        break
      }
    }
    if !needsSanitization {
      return text
    }

    var sanitized = String()
    sanitized.reserveCapacity(text.utf16.count)
    let units = Array(text.utf16)
    var index = 0
    while index < units.count {
      let unit = units[index]
      if unit == 0x0000 {
        sanitized.append("\u{FFFD}")
        index += 1
      } else if unit >= 0xD800 && unit <= 0xDBFF {
        if index + 1 < units.count {
          let next = units[index + 1]
          if next >= 0xDC00 && next <= 0xDFFF {
            let scalarValue =
              0x10000 + ((UInt32(unit - 0xD800) << 10) | UInt32(next - 0xDC00))
            if let scalar = Unicode.Scalar(scalarValue) {
              sanitized.unicodeScalars.append(scalar)
              index += 2
              continue
            }
          }
        }
        sanitized.append("\u{FFFD}")
        index += 1
      } else if unit >= 0xDC00 && unit <= 0xDFFF {
        sanitized.append("\u{FFFD}")
        index += 1
      } else if let scalar = Unicode.Scalar(unit) {
        sanitized.unicodeScalars.append(scalar)
        index += 1
      } else {
        sanitized.append("\u{FFFD}")
        index += 1
      }
    }
    return sanitized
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

    guard !rawMethod.isEmpty, rawMethod.utf8.allSatisfy(isHttpTokenByte) else {
      throw TurboRequestBuildError.invalidParameter("Invalid HTTP method.")
    }
    return asciiUppercased(rawMethod)
  }

  private static func validateAndBuildUrl(_ rawUrl: String) throws -> URL {
    guard !rawUrl.isEmpty, !containsControlOrSpaceCharacters(rawUrl) else {
      throw TurboRequestBuildError.invalidParameter("Invalid request URL.")
    }

    guard let schemeEnd = rawUrl.range(of: "://") else {
      throw TurboRequestBuildError.invalidParameter("Invalid request URL.")
    }
    let rawScheme = String(rawUrl[..<schemeEnd.lowerBound])
    guard isHttpOrHttpsScheme(rawScheme) else {
      throw TurboRequestBuildError.invalidParameter("Unsupported URL scheme.")
    }

    let afterScheme = rawUrl[schemeEnd.upperBound...]
    let authorityEnd =
      afterScheme.firstIndex(where: { $0 == "/" || $0 == "?" || $0 == "#" }) ?? afterScheme.endIndex
    let authority = afterScheme[..<authorityEnd]
    guard !authority.isEmpty else {
      throw TurboRequestBuildError.invalidParameter("Invalid request URL: missing host.")
    }

    // Reject userinfo (`@` in authority) without ever echoing the raw URL or credentials.
    if authority.contains("@") {
      throw TurboRequestBuildError.invalidParameter(
        "Invalid request URL: userinfo is not allowed."
      )
    }

    try validateAuthorityHostAndPort(authority)

    guard var components = URLComponents(string: rawUrl),
          let scheme = components.scheme,
          isHttpOrHttpsScheme(scheme),
          components.user == nil,
          components.password == nil,
          let host = components.host,
          !host.isEmpty
    else {
      throw TurboRequestBuildError.invalidParameter("Invalid request URL.")
    }

    // Strip #fragment before transmission.
    components.fragment = nil

    guard let url = components.url else {
      throw TurboRequestBuildError.invalidParameter("Invalid request URL.")
    }
    return url
  }

  private static func validateAuthorityHostAndPort(_ authority: Substring) throws {
    let hostPart: Substring
    let portPart: Substring?

    if authority.first == "[" {
      guard let closeBracket = authority.firstIndex(of: "]") else {
        throw TurboRequestBuildError.invalidParameter("Invalid IPv6 host in request URL.")
      }
      let ipv6Literal = String(authority[authority.index(after: authority.startIndex)..<closeBracket])
      guard isValidIPv6Literal(ipv6Literal) else {
        throw TurboRequestBuildError.invalidParameter("Invalid IPv6 host in request URL.")
      }
      hostPart = authority[...closeBracket]

      let remainder = authority[authority.index(after: closeBracket)...]
      if remainder.isEmpty {
        portPart = nil
      } else if remainder.first == ":" {
        portPart = remainder.dropFirst()
      } else {
        throw TurboRequestBuildError.invalidParameter("Invalid authority in request URL.")
      }
    } else {
      if authority.contains("[") || authority.contains("]") {
        throw TurboRequestBuildError.invalidParameter("Invalid host in request URL.")
      }
      if let colonIndex = authority.firstIndex(of: ":") {
        let afterColon = authority[authority.index(after: colonIndex)...]
        if afterColon.contains(":") {
          throw TurboRequestBuildError.invalidParameter("Invalid host or port in request URL.")
        }
        hostPart = authority[..<colonIndex]
        portPart = afterColon
      } else {
        hostPart = authority
        portPart = nil
      }

      guard isValidAsciiHostOrIPv4(hostPart) else {
        throw TurboRequestBuildError.invalidParameter("Invalid host in request URL.")
      }
    }

    guard !hostPart.isEmpty else {
      throw TurboRequestBuildError.invalidParameter("Invalid request URL: missing host.")
    }

    if let portPart = portPart {
      guard isValidPort(portPart) else {
        throw TurboRequestBuildError.invalidParameter("Invalid port in request URL.")
      }
    }
  }

  private static func isValidIPv6Literal(_ literal: String) -> Bool {
    guard !literal.isEmpty, literal.utf8.allSatisfy({ $0 >= 0x21 && $0 <= 0x7E }), !literal.contains("%") else {
      return false
    }
    var addr = in6_addr()
    return literal.withCString { cStr in
      inet_pton(AF_INET6, cStr, &addr) == 1
    }
  }

  private static func isValidAsciiHostOrIPv4(_ host: Substring) -> Bool {
    guard !host.isEmpty, host.utf8.count <= 253 else {
      return false
    }
    // Host must be strictly ASCII hostname/IPv4 characters (no non-ASCII / IDN).
    guard host.utf8.allSatisfy({ byte in
      (byte >= 0x30 && byte <= 0x39)      // 0-9
        || (byte >= 0x41 && byte <= 0x5A) // A-Z
        || (byte >= 0x61 && byte <= 0x7A) // a-z
        || byte == 0x2D                   // -
        || byte == 0x2E                   // .
    }) else {
      return false
    }

    // Allow a single trailing dot on domain names, but reject "." or ".." or leading ".".
    let normalizedHost: Substring
    if host.last == "." {
      normalizedHost = host.dropLast()
      guard !normalizedHost.isEmpty, normalizedHost.last != "." else {
        return false
      }
    } else {
      normalizedHost = host
    }
    guard normalizedHost.first != "." else {
      return false
    }

    let labels = normalizedHost.split(separator: ".", omittingEmptySubsequences: false)
    guard !labels.isEmpty else { return false }

    for label in labels {
      guard !label.isEmpty, label.count <= 63 else { return false }
      guard label.first != "-", label.last != "-" else { return false }
    }

    // Detect numeric / hex-dotted IPv4-like hosts (e.g. 999.999.999.999, 127.1, 0177.0.0.1,
    // 0x7f.0.0.1, 2130706433) and require canonical 4-octet decimal IPv4 without leading zeros.
    let allLabelsNumericOrHex = labels.allSatisfy(isNumericOrHexIPv4Label)
    if allLabelsNumericOrHex {
      guard host.last != "." else { return false }
      return isCanonicalIPv4(labels)
    }

    // Final TLD label must not be purely numeric or hex-literal (RFC 3696 / WHATWG IPv4 tail rule).
    if let lastLabel = labels.last, isNumericOrHexIPv4Label(lastLabel) {
      return false
    }

    return true
  }

  private static func isNumericOrHexIPv4Label(_ label: Substring) -> Bool {
    guard !label.isEmpty else { return false }
    if label.utf8.allSatisfy({ $0 >= 0x30 && $0 <= 0x39 }) {
      return true
    }
    if label.count > 2,
       (label.hasPrefix("0x") || label.hasPrefix("0X")),
       label.dropFirst(2).utf8.allSatisfy({ byte in
         (byte >= 0x30 && byte <= 0x39)
           || (byte >= 0x41 && byte <= 0x46)
           || (byte >= 0x61 && byte <= 0x66)
       })
    {
      return true
    }
    return false
  }

  private static func isCanonicalIPv4(_ labels: [Substring]) -> Bool {
    guard labels.count == 4 else { return false }
    for label in labels {
      guard !label.isEmpty, label.count <= 3 else { return false }
      guard label.utf8.allSatisfy({ $0 >= 0x30 && $0 <= 0x39 }) else { return false }
      if label.count > 1 && label.first == "0" {
        return false
      }
      guard let value = Int(label), (0...255).contains(value) else {
        return false
      }
    }
    return true
  }

  private static func isValidPort(_ port: Substring) -> Bool {
    guard !port.isEmpty, port.count <= 5 else { return false }
    guard port.utf8.allSatisfy({ $0 >= 0x30 && $0 <= 0x39 }) else { return false }
    guard let value = Int(port), (1...65535).contains(value) else { return false }
    return true
  }

  private static func parseDeclaredContentLength(from allHeaderFields: [AnyHashable: Any]) -> Int64? {
    var matchedLength: Int64?
    for (rawKey, rawValue) in allHeaderFields {
      let keyStr = (rawKey as? String) ?? String(describing: rawKey)
      guard asciiLowercased(keyStr) == "content-length" else { continue }
      let valueStr = (rawValue as? String) ?? String(describing: rawValue)
      guard let parsed = parseStrictDecimalInt64(valueStr) else {
        return nil
      }
      if let existing = matchedLength, existing != parsed {
        return nil
      }
      matchedLength = parsed
    }
    return matchedLength
  }

  private static func parseStrictDecimalInt64(_ raw: String) -> Int64? {
    let bytes = Array(raw.utf8)
    var start = 0
    var end = bytes.count
    while start < end && (bytes[start] == 0x20 || bytes[start] == 0x09) {
      start += 1
    }
    while end > start && (bytes[end - 1] == 0x20 || bytes[end - 1] == 0x09) {
      end -= 1
    }
    guard start < end else { return nil }

    var accumulator: Int64 = 0
    for i in start..<end {
      let byte = bytes[i]
      guard byte >= 0x30 && byte <= 0x39 else { return nil }
      let digit = Int64(byte - 0x30)
      let (multiplied, mulOverflow) = accumulator.multipliedReportingOverflow(by: 10)
      if mulOverflow { return nil }
      let (added, addOverflow) = multiplied.addingReportingOverflow(digit)
      if addOverflow { return nil }
      accumulator = added
    }
    return accumulator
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
    return value.utf8.allSatisfy { ($0 >= 0x20 && $0 <= 0x7E) || $0 == 0x09 }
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

  private static func asciiUppercased(_ text: String) -> String {
    guard text.utf8.contains(where: { $0 >= 0x61 && $0 <= 0x7A }) else {
      return text
    }
    var bytes = Array(text.utf8)
    for i in 0..<bytes.count {
      let byte = bytes[i]
      if byte >= 0x61 && byte <= 0x7A {
        bytes[i] = byte & ~0x20
      }
    }
    return String(decoding: bytes, as: UTF8.self)
  }

  private static func reasonPhrase(for statusCode: Int) -> String {
    switch statusCode {
    case 100: return "Continue"
    case 101: return "Switching Protocols"
    case 200: return "OK"
    case 201: return "Created"
    case 202: return "Accepted"
    case 203: return "Non-Authoritative Information"
    case 204: return "No Content"
    case 205: return "Reset Content"
    case 206: return "Partial Content"
    case 300: return "Multiple Choices"
    case 301: return "Moved Permanently"
    case 302: return "Found"
    case 303: return "See Other"
    case 304: return "Not Modified"
    case 307: return "Temporary Redirect"
    case 308: return "Permanent Redirect"
    case 400: return "Bad Request"
    case 401: return "Unauthorized"
    case 402: return "Payment Required"
    case 403: return "Forbidden"
    case 404: return "Not Found"
    case 405: return "Method Not Allowed"
    case 406: return "Not Acceptable"
    case 407: return "Proxy Authentication Required"
    case 408: return "Request Timeout"
    case 409: return "Conflict"
    case 410: return "Gone"
    case 411: return "Length Required"
    case 412: return "Precondition Failed"
    case 413: return "Payload Too Large"
    case 414: return "URI Too Long"
    case 415: return "Unsupported Media Type"
    case 416: return "Range Not Satisfiable"
    case 417: return "Expectation Failed"
    case 418: return "I'm a Teapot"
    case 422: return "Unprocessable Entity"
    case 426: return "Upgrade Required"
    case 428: return "Precondition Required"
    case 429: return "Too Many Requests"
    case 431: return "Request Header Fields Too Large"
    case 451: return "Unavailable For Legal Reasons"
    case 500: return "Internal Server Error"
    case 501: return "Not Implemented"
    case 502: return "Bad Gateway"
    case 503: return "Service Unavailable"
    case 504: return "Gateway Timeout"
    case 505: return "HTTP Version Not Supported"
    default:
      return ""
    }
  }
}
