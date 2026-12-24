// A stand-in room server that gives a host its room and then ends it, the
// way the real one does when a room reaches its age limit (a day): the
// room frame, then {t:"err", reason:"expired"} and a close. The real limit
// cannot be reached in a test. Companion to room_expired.sh.
//   PORT       where to listen (default 8799)
//   EXPIRE_MS  how long the room lives (default 4000)
// Prints "LISTENING <port>", "ROOM <code>" and "EXPIRED <code>". Node's
// standard library has no WebSocket server, so the two frames this needs
// are written by hand: unmasked text frames out, and whatever the game
// sends is read and dropped.
import http from "node:http";
import crypto from "node:crypto";

const PORT = Number(process.env.PORT || 8799);
const EXPIRE_MS = Number(process.env.EXPIRE_MS || 4000);
const CODE = "QXKZV";

function text_frame(obj) {
  const body = Buffer.from(JSON.stringify(obj));
  if (body.length >= 126) throw new Error("frame too long for this stand-in");
  return Buffer.concat([Buffer.from([0x81, body.length]), body]);
}

const server = http.createServer((req, res) => { res.writeHead(404); res.end(); });
server.on("upgrade", (req, socket) => {
  const key = req.headers["sec-websocket-key"];
  const accept = crypto.createHash("sha1")
      .update(key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11").digest("base64");
  socket.write("HTTP/1.1 101 Switching Protocols\r\n" +
               "Upgrade: websocket\r\nConnection: Upgrade\r\n" +
               "Sec-WebSocket-Accept: " + accept + "\r\n\r\n");
  socket.on("data", () => {});
  socket.on("error", () => {});
  if (!/[?&]role=host(&|$)/.test(req.url || "") || /[?&]code=/.test(req.url || "")) {
    // A reclaim of the room that was just ended, or anything else.
    socket.write(text_frame({ t: "err", reason: "no-such-room" }));
    socket.end(Buffer.from([0x88, 0x00]));
    return;
  }
  socket.write(text_frame({ t: "room", code: CODE, token: "stand-in-token" }));
  console.log("ROOM " + CODE);
  setTimeout(() => {
    socket.write(text_frame({ t: "err", reason: "expired" }));
    socket.end(Buffer.from([0x88, 0x00]));
    console.log("EXPIRED " + CODE);
  }, EXPIRE_MS);
});
server.listen(PORT, "127.0.0.1", () => console.log("LISTENING " + PORT));
setTimeout(() => process.exit(0), 120000);
