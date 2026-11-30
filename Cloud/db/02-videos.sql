-- Vídeos capturados pelo drone, um por ocorrência.
-- Executado na criação do volume. Em um banco existente, aplique com:
--   docker compose exec -T db psql -U valkyreye -d valkyreye < db/02-videos.sql

CREATE TABLE IF NOT EXISTS videos (
    ocorrencia    BIGINT PRIMARY KEY
                  REFERENCES ocorrencias (id) ON DELETE CASCADE,
    recebido_em   TIMESTAMPTZ NOT NULL DEFAULT now(),
    -- Tamanho do H.264 bruto enviado pelo receptor, em bytes.
    tamanho_bruto INTEGER NOT NULL CHECK (tamanho_bruto > 0),
    -- Vídeo convertido para MP4 (H.264 + faststart), pronto para o navegador.
    mp4           BYTEA NOT NULL
);
