FROM node:22-slim
WORKDIR /app

COPY package.json package-lock.json* ./
# install ALL deps — typescript/@types/node are devDependencies needed by `tsc` below
RUN npm ci || npm install

COPY tsconfig.json ./
COPY src ./src
RUN npx tsc

CMD ["node", "dist/index.js"]
