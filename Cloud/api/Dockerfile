FROM node:22-alpine

WORKDIR /app
# ffmpeg converte o H.264 bruto do drone em MP4 (rota /ocorrencias/:id/video).
RUN apk add --no-cache ffmpeg
ENV NODE_ENV=production

COPY package.json package-lock.json ./
RUN npm ci --omit=dev && npm cache clean --force

COPY src ./src

USER node
EXPOSE 3000
CMD ["node", "src/index.js"]
