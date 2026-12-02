import std.cli
import std.http
import std.httpTls
import std.io
import std.json
import std.log
import std.sync.{Mutex, withLock}
import std.text.{StringOps}

#derive(Json)
struct NewUser(pub val name: String)

#derive(Json)
struct User(pub val id: Int, pub val name: String)

class Users {
    val mutex: Mutex = Mutex()
    val entries: List<User> = [User(7, "Ada")]

    fn get(request: http.Request): http.Response {
        val id = match request.pathInt("id") {
            Ok(Some(value)) => value,
            _ => return http.Response.text(400, "expected an integer id"),
        }
        withLock(mutex) {
            for user in entries {
                if user.id == id { return http.Response.json(user, User.jsonCodec()) }
            }
            http.Response.text(404, "not found")
        }
    }

    fn create(request: http.Request): http.Response {
        val input = match request.json(NewUser.jsonCodec()) {
            Ok(value) => value,
            Err(error) => return http.Response.text(400, error.message()),
        }
        val user = withLock(mutex) {
            val user = User(entries[entries.size - 1].id + 1, input.name)
            entries.add(user)
            user
        }
        http.Response.json(user, User.jsonCodec(), code: 201)
    }
}

async fn getUpstream(url: String, options: http.HttpClientOptions, logger: log.Logger): http.Response {
    match await http.httpGet(url, options) {
        Ok(response) => http.Response.bytes(response.status, "application/octet-stream", response.body),
        Err(error) => {
            val _ = logger.error(error.message())
            http.Response.text(502, "upstream unavailable")
        },
    }
}

fn usageError(message: String): Int {
    val _ = io.writeError(message + "\n")
    2
}

fn pem(path: String): Bytes {
    match io.readBytes(path) { Ok(value) => value, Err(error) => throw Exception(error.message()) }
}

async fn main(): Int {
    val spec = cli.Command("users").option("--host").option("--port")
        .option("--cert").option("--key").option("--upstream").option("--ca")
    val arguments = match cli.parseArgs(spec) {
        Ok(Run(command)) => command,
        Ok(Help(usage)) => { print(usage); return 0 },
        Err(problem) => return usageError(problem.message()),
    }
    if arguments.positionals.size != 0 { return usageError("unexpected positional arguments") }
    val host = arguments.value("--host") ?? "127.0.0.1"
    val port = match (arguments.value("--port") ?? "0").parseInt() {
        Ok(number) => number,
        Err(_) => return usageError("--port must be an integer"),
    }
    val cert = arguments.value("--cert")
    val key = arguments.value("--key")
    if (cert == None) != (key == None) { return usageError("--cert and --key must be supplied together") }
    val started = match cert {
        Some(file) => httpTls.listenTls(port, pem(file), pem(key.unwrap()), host: host),
        None => http.listen(port, host: host),
    }
    val listener = match started {
        Ok(value) => value,
        Err(error) => throw Exception(error.message()),
    }
    defer listener.close()
    val users = Users()
    val logger = log.Logger("users", format: log.LogFormat.Json)
    val router = http.Router()
    router.get("/users/{id}", async (request: http.Request): http.Response => { users.get(request) })
    router.post("/users", async (request: http.Request): http.Response => { users.create(request) })
    if let Some(url) = arguments.value("--upstream") {
        val ca = arguments.value("--ca").map { pem(it) }
        val options = http.HttpClientOptions(caPem: ca)
        router.get("/upstream", (request: http.Request) => { getUpstream(url, options, logger) })
    }
    print(listener.port())
    await router.serve(listener)
    0
}
