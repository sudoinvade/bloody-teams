// Writes app/pictures.blood: the logo, the symbols of the Rust app and a few emoji as pixels.
// Blood 0.0.23 cannot put files into a program, and its window has no color emoji on Linux.
// Run it with node when a picture changes. It needs Playwright and the font Noto Color Emoji.
const { chromium } = require("playwright");
const { readFileSync, writeFileSync } = require("fs");
const { join } = require("path");
const { deflateRawSync } = require("zlib");

const symbols = join(__dirname, "../../crates/app/assets/symbols");
const SOFT = "#c9bebf", ACCENT = "#ff5c66", INK = "#f2eeee", FAINT = "#8d8183";
const SYMBOL_SIDE = 48, EMOJI_SIDE = 48, LOGO_SIDE = 64;

// name: [file, color]
const SYMBOLS = {
  activity: ["notifications", SOFT], chat: ["chat_bubble", SOFT], "chat-on": ["chat_bubble_fill", ACCENT],
  teams: ["group", SOFT], "teams-on": ["group_fill", ACCENT], "activity-on": ["notifications_fill", ACCENT],
  calendar: ["calendar_month", SOFT], "calendar-on": ["calendar_month_fill", ACCENT],
  calls: ["call", SOFT], "calls-on": ["call_fill", ACCENT],
  reload: ["refresh", SOFT], search: ["search", FAINT], edit: ["edit", SOFT], down: ["keyboard_arrow_down", SOFT], right: ["chevron_right", SOFT],
  muted: ["notifications_off", SOFT], video: ["videocam", INK], people: ["group", INK],
  format: ["format_color_text", SOFT], mood: ["mood", SOFT], attach: ["attach_file", SOFT], add: ["add", SOFT],
  send: ["send", FAINT], "send-on": ["send", ACCENT],
  available: ["status_available", "#41c463"], away: ["status_away", "#e8b339"], busy: ["status_dot", "#e5303f"], offline: ["status_offline", FAINT],
};
const EMOJI = ["👍", "❤", "🎉", "😊", "🚀", "😂", "📷"];

(async () => {
  const browser = await chromium.launch();
  const page = await browser.newPage();
  const parts = [], table = [];
  const add = async (name, side, source) => {
    const pixels = await page.evaluate(async ({ side, source }) => {
      const canvas = new OffscreenCanvas(side, side);
      const ctx = canvas.getContext("2d");
      if (source.emoji) {
        ctx.font = `${side * 0.82}px "Noto Color Emoji"`;
        ctx.textAlign = "center";
        const m = ctx.measureText(source.emoji);
        ctx.fillText(source.emoji, side / 2, (side + m.actualBoundingBoxAscent - m.actualBoundingBoxDescent) / 2);
      } else {
        const image = new Image();
        image.src = source.url;
        await image.decode();
        ctx.drawImage(image, 0, 0, side, side);
        if (source.color) {
          ctx.globalCompositeOperation = "source-in";
          ctx.fillStyle = source.color;
          ctx.fillRect(0, 0, side, side);
        }
      }
      return Array.from(ctx.getImageData(0, 0, side, side).data);
    }, { side, source });
    // Fully see-through pixels all become the same, which packs better.
    for (let i = 0; i < pixels.length; i += 4) if (pixels[i + 3] === 0) pixels[i] = pixels[i + 1] = pixels[i + 2] = 0;
    parts.push(Buffer.from(pixels));
    table.push(`    Picture { name: "${name}", side: ${side} },`);
  };
  const png = readFileSync(join(__dirname, "bloody-teams-256.png")).toString("base64");
  await add("logo", LOGO_SIDE, { url: `data:image/png;base64,${png}` });
  for (const [name, [file, color]] of Object.entries(SYMBOLS)) {
    // Larger numbers in the size attributes make the browser draw the lines at full sharpness.
    const svg = readFileSync(join(symbols, `${file}.svg`), "utf8")
      .replace(/(<svg[^>]*?) height="[^"]*"/, "$1").replace(/(<svg[^>]*?) width="[^"]*"/, "$1")
      .replace("<svg", `<svg width="${SYMBOL_SIDE}" height="${SYMBOL_SIDE}"`);
    await add(name, SYMBOL_SIDE, { url: `data:image/svg+xml;base64,${Buffer.from(svg).toString("base64")}`, color });
  }
  for (const emoji of EMOJI) await add(emoji, EMOJI_SIDE, { emoji });
  await browser.close();

  const text = deflateRawSync(Buffer.concat(parts), { level: 9 }).toString("base64");
  const lines = text.match(/.{1,120}/g);
  writeFileSync(join(__dirname, "../app/pictures.blood"), `/// Pictures as pixels. Made by assets/embed-pictures.js, do not edit.
namespace teams.app

struct Picture { name: str, side: u64 }

/// In the order in which their pixels follow each other.
const PICTURES: [Picture; ${table.length}] = [
${table.join("\n")}
]

const PICTURE_BYTES: u64 = ${parts.reduce((n, p) => n + p.length, 0)}
/// Red, green, blue and opacity of every pixel, packed with DEFLATE, in Base64.
const PICTURE_TEXT: [str; ${lines.length}] = [
${lines.map((line) => `    "${line}",`).join("\n")}
]
`);
})();
