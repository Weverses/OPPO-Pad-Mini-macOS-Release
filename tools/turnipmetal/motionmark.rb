# SPDX-License-Identifier: BSD-2-Clause-Patent
# Serve a local MotionMark checkout to Safari on the tablet, for this SSH session only.
require "socket"
require "json"
require "uri"
require "timeout"
STDOUT.sync = true
files = Dir.glob("MotionMark/**/*").select { |name| File.file?(name) && !File.symlink?(name) }
types = {".html"=>"text/html; charset=utf-8", ".css"=>"text/css", ".js"=>"text/javascript",
         ".png"=>"image/png", ".jpg"=>"image/jpeg", ".svg"=>"image/svg+xml", ".json"=>"application/json",
         ".woff"=>"font/woff", ".woff2"=>"font/woff2"}
server = TCPServer.new("localhost", 0)
puts server.addr[1]
Thread.new { STDIN.read; exit }
loop do
  Thread.new(server.accept) do |client|
    begin
      Timeout.timeout(20) do
        method, url = client.gets.to_s.split
        name = URI::DEFAULT_PARSER.unescape(url.split("?").first).delete_prefix("/")
        size = 0
        while (line = client.gets) && !line.strip.empty?
          size = $1.to_i if line =~ /^content-length:\s*(\d+)/i
        end
        status, type, body = "200 OK", "text/plain", "ok"
        if method == "GET" && files.include?(name)
          type = types.fetch(File.extname(name), "application/octet-stream")
          body = File.binread(name)
          body += File.binread("motionmark.html") if name == "MotionMark/index.html"
          puts JSON.generate(["begin", url]) if name.start_with?("MotionMark/tests/core/") && name.end_with?(".html")
        elsif method == "POST" && %w[viewport motion].include?(name) && size.between?(1, 9000000)
          puts JSON.generate([name, JSON.parse(client.read(size))])
        else
          status, body = "404 Not Found", "not found"
        end
        client.write("HTTP/1.1 #{status}\r\nContent-Type: #{type}\r\nContent-Length: #{body.bytesize}\r\nConnection: close\r\n\r\n")
        client.write(body)
      end
    rescue StandardError => e
      warn e.message
    ensure
      client.close
    end
  end
end
