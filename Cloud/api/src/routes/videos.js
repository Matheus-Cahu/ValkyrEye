import { spawn } from "node:child_process";
import { mkdtemp, readFile, rm } from "node:fs/promises";
import { tmpdir } from "node:os";
import { join } from "node:path";
import express, { Router } from "express";
import { pool } from "../db.js";
import { HttpError, badRequest, notFound, positiveIntegerParam } from "../http.js";

/** Limite do H.264 bruto aceito (o drone grava ~1 s, até 120 kB). */
const MAX_BRUTO = 1024 * 1024;
const FFMPEG_TIMEOUT_MS = 30_000;
const FPS_PADRAO = 15;

/**
 * Converte o fluxo H.264 bruto (Annex B, como chega da porta 11111 do Tello)
 * em MP4 reproduzível no navegador. Recodifica em vez de só remuxar: o clipe
 * pode começar fora de um quadro-chave, e o decodificador descarta o que não
 * puder montar.
 */
async function h264ParaMp4(bruto, fps) {
  const dir = await mkdtemp(join(tmpdir(), "valkyreye-video-"));
  const saida = join(dir, "video.mp4");
  try {
    await new Promise((resolve, reject) => {
      const ffmpeg = spawn(
        "ffmpeg",
        [
          "-hide_banner", "-loglevel", "error", "-nostdin",
          "-f", "h264", "-framerate", String(fps), "-i", "pipe:0",
          "-an", "-c:v", "libx264", "-preset", "veryfast", "-pix_fmt", "yuv420p",
          "-movflags", "+faststart", "-f", "mp4", saida,
        ],
        { stdio: ["pipe", "ignore", "pipe"] }
      );
      let erro = "";
      const timer = setTimeout(() => ffmpeg.kill("SIGKILL"), FFMPEG_TIMEOUT_MS);
      ffmpeg.stderr.on("data", (chunk) => {
        if (erro.length < 2000) erro += chunk;
      });
      ffmpeg.on("error", (err) => {
        clearTimeout(timer);
        reject(err.code === "ENOENT" ? new HttpError(503, "ffmpeg não está instalado") : err);
      });
      ffmpeg.on("close", (code) => {
        clearTimeout(timer);
        if (code === 0) resolve();
        else reject(new HttpError(422, `Vídeo H.264 não decodificável: ${erro.trim().slice(0, 300) || `ffmpeg saiu com ${code}`}`));
      });
      // EPIPE quando o ffmpeg desiste antes de ler tudo; o código de saída informa o erro.
      ffmpeg.stdin.on("error", () => {});
      ffmpeg.stdin.end(bruto);
    });
    const mp4 = await readFile(saida);
    if (mp4.length === 0) throw new HttpError(422, "Nenhum quadro decodificado no vídeo");
    return mp4;
  } finally {
    await rm(dir, { recursive: true, force: true });
  }
}

/** Interpreta um cabeçalho Range de intervalo único. null = arquivo inteiro. */
function parseRange(header, size) {
  const match = /^bytes=(\d*)-(\d*)$/.exec(header ?? "");
  if (!match || (match[1] === "" && match[2] === "")) return null;
  let start;
  let end;
  if (match[1] === "") {
    start = Math.max(0, size - Number(match[2]));
    end = size - 1;
  } else {
    start = Number(match[1]);
    end = match[2] === "" ? size - 1 : Math.min(Number(match[2]), size - 1);
  }
  return start <= end && start < size ? { start, end } : "invalid";
}

// Montado em /ocorrencias/:id/video.
export const videos = Router({ mergeParams: true });

/**
 * PUT /ocorrencias/:id/video?fps=15
 * Corpo: H.264 bruto (application/octet-stream). Substitui o vídeo anterior.
 */
videos.put(
  "/",
  express.raw({ type: "application/octet-stream", limit: MAX_BRUTO }),
  async (req, res) => {
    const id = positiveIntegerParam(req.params.id);
    if (!Buffer.isBuffer(req.body) || req.body.length === 0) {
      throw badRequest("Envie o vídeo H.264 com Content-Type: application/octet-stream");
    }
    const fps = req.query.fps === undefined ? FPS_PADRAO : Number(req.query.fps);
    if (!Number.isInteger(fps) || fps < 1 || fps > 60) throw badRequest("fps deve estar entre 1 e 60");

    const existe = await pool.query("SELECT 1 FROM ocorrencias WHERE id = $1", [id]);
    if (!existe.rowCount) throw notFound("Ocorrência não encontrada");

    const mp4 = await h264ParaMp4(req.body, fps);
    const { rows } = await pool.query(
      "INSERT INTO videos (ocorrencia, tamanho_bruto, mp4) VALUES ($1, $2, $3) " +
        "ON CONFLICT (ocorrencia) DO UPDATE SET recebido_em = now(), " +
        "tamanho_bruto = EXCLUDED.tamanho_bruto, mp4 = EXCLUDED.mp4 " +
        "RETURNING ocorrencia, recebido_em, tamanho_bruto, length(mp4) AS tamanho_mp4",
      [id, req.body.length, mp4]
    );
    console.log(`Vídeo da ocorrência ${id} recebido: ${req.body.length} B brutos, ${mp4.length} B MP4`);
    res.status(201).location(`/ocorrencias/${id}/video`).json(rows[0]);
  }
);

videos.get("/", async (req, res) => {
  const id = positiveIntegerParam(req.params.id);
  const { rows } = await pool.query(
    "SELECT recebido_em, mp4 FROM videos WHERE ocorrencia = $1",
    [id]
  );
  if (!rows.length) throw notFound("Vídeo não encontrado");
  const { mp4, recebido_em: recebidoEm } = rows[0];

  res
    .type("mp4")
    .set("Accept-Ranges", "bytes")
    .set("Cache-Control", "private, no-cache")
    .set("Last-Modified", recebidoEm.toUTCString());

  const range = parseRange(req.headers.range, mp4.length);
  if (range === "invalid") {
    return res.status(416).set("Content-Range", `bytes */${mp4.length}`).end();
  }
  if (range) {
    return res
      .status(206)
      .set("Content-Range", `bytes ${range.start}-${range.end}/${mp4.length}`)
      .send(mp4.subarray(range.start, range.end + 1));
  }
  res.send(mp4);
});

videos.delete("/", async (req, res) => {
  const id = positiveIntegerParam(req.params.id);
  const { rowCount } = await pool.query("DELETE FROM videos WHERE ocorrencia = $1", [id]);
  if (!rowCount) throw notFound("Vídeo não encontrado");
  res.status(204).end();
});
