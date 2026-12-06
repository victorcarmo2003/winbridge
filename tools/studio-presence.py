#!/usr/bin/env python3
"""Discord Rich Presence para o Roblox Studio rodando no WinBridge.

    python3 tools/studio-presence.py [PID]
    python3 tools/studio-presence.py presence on|off|status
    python3 tools/studio-presence.py privacy on|off|hide <placeId>|show <placeId>

Mostra no Discord (ou Vesktop/arRPC) o app "Roblox Studio", o place aberto e o tempo
desde que ele foi aberto, com a imagem do place (ícone do jogo publicado) como ícone
pequeno. Sai quando o processo PID (o Studio, passado pelo launcher) termina; sem PID,
sai quando não há mais janelas do Studio.

Configuração em ~/.config/winbridge/studio-presence.conf (linhas chave=valor, todas
opcionais):
    client_id=<Application ID do app "Roblox Studio" no Discord Developer Portal>
    large_image=<chave do asset do ícone no app, padrão "studio"; ou uma URL https>
    enabled=yes | no
    privacy=on | off   (on: só "Roblox Studio" e o tempo, sem place nem ícone; off: tudo)
    private_places=<placeIds separados por vírgula, sempre mostrados como privacy on>
Sem client_id (nem WB_DISCORD_CLIENT_ID no ambiente) usa o app "ROBLOX" do próprio Discord
(363445589247131668), com o ícone dele: o Discord mostra "Jogando ROBLOX", e "Roblox Studio"
vai na primeira linha, o place na segunda. O Studio não está na base de jogos do Discord,
então nada o faz contar como jogo para as missões. O modo é relido a cada 5 s, então
`roblox-studio presence off` ou `privacy on` vale na hora, com o Studio aberto.

Lê o título da janela pelo hyprctl ("<place> - Roblox Studio") e o placeId do log do
Studio. Só a biblioteca padrão do Python.

SPDX-License-Identifier: LGPL-2.1-or-later
"""
import calendar
import glob
import json
import os
import re
import socket
import struct
import subprocess
import sys
import time
import urllib.request
import uuid

CLASSE = "robloxstudiobeta.exe"
ROBLOX_APP = "363445589247131668"            # o app "ROBLOX" do Discord
CONF = os.path.join(os.environ.get("XDG_CONFIG_HOME") or os.path.expanduser("~/.config"),
                    "winbridge", "studio-presence.conf")


def config():
    c = {}
    try:
        with open(CONF) as f:
            for linha in f:
                linha = linha.strip()
                if linha and not linha.startswith("#") and "=" in linha:
                    k, v = linha.split("=", 1)
                    c[k.strip()] = v.strip()
    except OSError:
        pass
    if os.environ.get("WB_DISCORD_CLIENT_ID"):
        c["client_id"] = os.environ["WB_DISCORD_CLIENT_ID"]
    if not c.get("client_id"):
        c["client_id"] = ROBLOX_APP
    return c


def gravar_config(muda):
    """Troca as chaves de `muda` no arquivo de configuração, mantendo o resto."""
    linhas = []
    try:
        with open(CONF) as f:
            linhas = f.read().splitlines()
    except OSError:
        pass
    restantes = dict(muda)
    for i, linha in enumerate(linhas):
        k = linha.split("=", 1)[0].strip()
        if "=" in linha and not linha.lstrip().startswith("#") and k in restantes:
            linhas[i] = f"{k}={restantes.pop(k)}"
    linhas += [f"{k}={v}" for k, v in restantes.items()]
    os.makedirs(os.path.dirname(CONF), exist_ok=True)
    with open(CONF, "w") as f:
        f.write("\n".join(linhas) + "\n")


def privacidade(c):
    """privacy on (o antigo "minimal") esconde place e ícone"""
    return c.get("privacy", "off") in ("on", "minimal")


def privados(c):
    return [p for p in c.get("private_places", "").replace(" ", "").split(",") if p]


USO = """uso:
  roblox-studio presence on|off|status     liga/desliga o Rich Presence (vale na hora)
  roblox-studio privacy on|off             on: só "Roblox Studio" e o tempo; off: place e ícone também
  roblox-studio privacy hide <placeId>     esse place sempre aparece como privacy on
  roblox-studio privacy show <placeId>     tira o place da lista"""


def status(c):
    print(f"presence: {'off' if c.get('enabled', 'yes') == 'no' else 'on'}")
    print(f"privacy:  {'on' if privacidade(c) else 'off'}")
    print(f"places escondidos: {', '.join(privados(c)) or '(nenhum)'}")
    if c["client_id"] == ROBLOX_APP:
        print(f"app do Discord: ROBLOX (sem client_id em {CONF})")
    else:
        print(f"app do Discord: {c['client_id']}")


def comando(grupo, args):
    c = config()
    acao = args[0] if args else "status"
    if acao in ("help", "--help", "-h"):
        print(USO)
        return 0
    if acao == "status":
        status(c)
        return 0
    if grupo == "presence" and acao in ("on", "off", "enable", "disable"):
        liga = acao in ("on", "enable")
        gravar_config({"enabled": "yes" if liga else "no"})
        print("Rich Presence " + ("ligado" if liga else "desligado"))
        return 0
    if grupo == "privacy" and acao in ("on", "off", "full", "minimal"):
        liga = acao in ("on", "minimal")
        gravar_config({"privacy": "on" if liga else "off"})
        print("privacy " + ("on: só Roblox Studio e o tempo" if liga else "off: place e ícone também"))
        return 0
    if grupo == "privacy" and acao in ("hide", "show") and len(args) == 2 and args[1].isdigit():
        lista = privados(c)
        if acao == "hide" and args[1] not in lista:
            lista.append(args[1])
        if acao == "show":
            lista = [p for p in lista if p != args[1]]
        gravar_config({"private_places": ",".join(lista)})
        print(f"place {args[1]} {'escondido' if acao == 'hide' else 'visível de novo'}")
        return 0
    print(USO, file=sys.stderr)
    return 2


class Discord:
    def __init__(self, client_id):
        self.client_id = client_id
        self.s = None

    def conectar(self):
        run = os.environ.get("XDG_RUNTIME_DIR") or f"/run/user/{os.getuid()}"
        bases = [run, os.path.join(run, "app/com.discordapp.Discord"),
                 os.path.join(run, "app/dev.vencord.Vesktop"), os.path.join(run, ".flatpak/dev.vencord.Vesktop/xdg-run"),
                 os.path.join(run, "snap.discord"), "/tmp"]
        for b in bases:
            for i in range(10):
                p = os.path.join(b, f"discord-ipc-{i}")
                if not os.path.exists(p):
                    continue
                try:
                    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                    s.settimeout(5)
                    s.connect(p)
                    self.s = s
                    self.enviar(0, {"v": 1, "client_id": self.client_id})
                    self.ler()               # READY (ou erro, que fecha a conexão)
                    return True
                except OSError:
                    self.fechar()
        return False

    def enviar(self, op, dados):
        corpo = json.dumps(dados).encode()
        self.s.sendall(struct.pack("<II", op, len(corpo)) + corpo)

    def ler(self):
        cab = self._exato(8)
        op, n = struct.unpack("<II", cab)
        dados = json.loads(self._exato(n) or b"{}")
        if op == 2:                          # CLOSE
            raise OSError(dados.get("message", "fechado pelo Discord"))
        return dados

    def _exato(self, n):
        b = b""
        while len(b) < n:
            p = self.s.recv(n - len(b))
            if not p:
                raise OSError("conexão fechada")
            b += p
        return b

    def atividade(self, pid, act):
        self.enviar(1, {"cmd": "SET_ACTIVITY", "args": {"pid": pid, "activity": act}, "nonce": str(uuid.uuid4())})
        self.ler()

    def fechar(self):
        if self.s:
            try:
                self.s.close()
            except OSError:
                pass
        self.s = None


def janela_studio():
    """(título, pid) da janela principal do Studio, ou None"""
    try:
        out = subprocess.run(["hyprctl", "clients", "-j"], capture_output=True, timeout=5).stdout
        clientes = json.loads(out or b"[]")
    except (OSError, ValueError, subprocess.SubprocessError):
        return None
    melhores = [c for c in clientes if c.get("class", "").lower() == CLASSE and c.get("title", "").endswith("Roblox Studio")]
    if not melhores:
        return None
    melhores.sort(key=lambda c: c.get("focusHistoryID", 99))
    return melhores[0]["title"], melhores[0].get("pid", 0)


def nome_place(titulo):
    m = re.match(r"^(.*) - Roblox Studio$", titulo)
    if not m:
        return None
    nome = m.group(1).strip()
    nome = re.sub(r"^\[(.*)\]$", r"\1", nome)      # "[Nome]": place do cloud
    return nome or None


def place_id(desde):
    """placeId do place aberto desde `desde` (epoch), pelo log do Studio: um place local
    não tem id, e o do place anterior não serve"""
    prefixo = os.environ.get("WB_PREFIX") or os.path.expanduser("~/.local/share/winbridge/default")
    logs = glob.glob(os.path.join(prefixo, "drive_c/users/*/AppData/Local/Roblox/logs/*Studio*_last.log"))
    if not logs:
        return None
    log = max(logs, key=os.path.getmtime)
    achado = None
    try:
        with open(log, "rb") as f:
            for linha in f:
                if b"placeId" in linha:
                    m = re.search(rb"(?:publish-status|Publish succeeded) for placeId (\d+)", linha)
                    t = re.match(rb"(\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d)", linha)
                    if m and t and calendar.timegm(time.strptime(t.group(1).decode(), "%Y-%m-%dT%H:%M:%S")) >= desde - 120:
                        achado = m.group(1).decode()
    except OSError:
        return None
    return achado if achado and achado != "0" else None


_icone_app = {}


def icone_app(client_id):
    """URL https do ícone de um app do Discord (None sem rede)"""
    if client_id not in _icone_app:
        try:
            req = urllib.request.Request(f"https://discord.com/api/v9/applications/{client_id}/rpc",
                                         headers={"User-Agent": "studio-presence"})
            with urllib.request.urlopen(req, timeout=10) as r:
                h = json.load(r).get("icon")
        except (OSError, ValueError):
            return None
        _icone_app[client_id] = h and f"https://cdn.discordapp.com/app-icons/{client_id}/{h}.png?size=512"
    return _icone_app[client_id]


_icones = {}


def icone_place(pid):
    if pid in _icones:
        return _icones[pid]
    url = None
    try:
        req = urllib.request.Request(
            f"https://thumbnails.roblox.com/v1/places/gameicons?placeIds={pid}&size=512x512&format=Png&isCircular=false",
            headers={"User-Agent": "studio-presence"})
        with urllib.request.urlopen(req, timeout=10) as r:
            d = json.load(r).get("data") or []
        if d and d[0].get("state") == "Completed":
            url = d[0].get("imageUrl")
    except (OSError, ValueError):
        return None                          # sem rede: tenta de novo depois
    _icones[pid] = url
    return url


def vivo(pid):
    try:
        os.kill(pid, 0)
        return True
    except ProcessLookupError:
        return False
    except PermissionError:
        return True


def main():
    c = config()
    alvo = int(sys.argv[1]) if len(sys.argv) > 1 else 0
    seco = os.environ.get("WB_STUDIO_PRESENCE_DRY") == "1"
    d = Discord(c["client_id"])
    ultimo, desde, sem_janela = None, int(time.time()), 0
    while True:
        if alvo and not vivo(alvo):
            break
        j = janela_studio()
        if not j:
            sem_janela += 1
            if not alvo and sem_janela > 12:
                break
            time.sleep(5)
            continue
        sem_janela = 0
        c = config()
        if c["client_id"] != d.client_id:    # outro app: recomeça com ele
            d.fechar()
            d.client_id, ultimo = c["client_id"], None
        roblox = c["client_id"] == ROBLOX_APP
        large = c.get("large_image") or (icone_app(ROBLOX_APP) if roblox else None) or "studio"
        modo = "off" if c.get("enabled", "yes") == "no" else ("minimal" if privacidade(c) else "full")
        titulo, _ = j
        nome = nome_place(titulo)
        if nome != (ultimo or {}).get("nome"):
            desde = int(time.time())         # tempo no place atual
        pid_place = place_id(desde) if nome else None
        if pid_place and str(pid_place) in privados(c):
            modo = "minimal"
        if modo == "off":
            if ultimo and ultimo.get("act") is not None and d.s:
                try:
                    d.atividade(alvo or os.getpid(), None)
                except OSError:
                    d.fechar()
            ultimo = {"nome": nome, "act": None}
            time.sleep(5)
            continue
        act = {"assets": {"large_image": large, "large_text": "Roblox Studio"},
               "timestamps": {"start": desde}}
        if roblox:                           # o app se chama ROBLOX: o nome vai no texto
            act["details"] = "Roblox Studio"
        if modo == "minimal":
            pass                             # só "Roblox Studio" e o tempo
        elif nome:
            act["state" if roblox else "details"] = nome
            icone = icone_place(pid_place) if pid_place else None
            if icone:
                act["assets"]["small_image"] = icone
                act["assets"]["small_text"] = nome
        if seco:
            print(json.dumps(act, ensure_ascii=False), flush=True)
            return
        estado = {"nome": nome, "act": act}
        if estado != ultimo or not d.s:
            try:
                if not d.s and not d.conectar():
                    time.sleep(15)
                    continue
                d.atividade(alvo or os.getpid(), act)
                ultimo = estado
            except OSError:
                d.fechar()
        time.sleep(5)
    if d.s:
        try:
            d.atividade(alvo or os.getpid(), None)
        except OSError:
            pass
        d.fechar()


if __name__ == "__main__":
    if len(sys.argv) > 1 and sys.argv[1] in ("help", "--help", "-h"):
        print("roblox-studio [arquivo.rbxl | args do Studio]   abre o Roblox Studio")
        print(USO.replace("uso:\n", ""))
        sys.exit(0)
    if len(sys.argv) > 1 and sys.argv[1] in ("presence", "privacy"):
        sys.exit(comando(sys.argv[1], sys.argv[2:]))
    try:
        main()
    except KeyboardInterrupt:
        pass
