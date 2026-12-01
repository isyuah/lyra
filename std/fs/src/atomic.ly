import std.io.{ByteBuffer, File, IoError, IoErrorKind, Reader, TransferFailure, copy as copyStream}

fn beforePublish<T>(value: Result<T, IoError>, count: Int = 0): Result<T, TransferFailure> {
    match value { Ok(result) => Ok(result), Err(error) => Err(TransferFailure(count, Error(error))) }
}

fn fillTemporary<R: Reader>(file: File, input: R, buffer: ByteBuffer, sync: Bool): Result<Int, TransferFailure> {
    defer file.close()
    val count = copyStream(input, file, buffer)?
    beforePublish(if sync { file.sync() } else { file.flush() }, count)?
    Ok(count)
}

/// Copy into a same-directory temporary file and replace the destination only after successful completion.
/// `sync` requests persistence of file data before publishing. It does not sync the parent directory.
pub fn atomicWriteFrom<R: Reader>(path: String, input: R, sync: Bool = false,
    buffer: ByteBuffer = ByteBuffer(65536)): Result<Int, TransferFailure> {
    atomicWriteFrom(beforePublish(Path.fromText(path))?, input, sync, buffer)
}

/// Stream into a temporary file beside the native target and replace the target on success.
/// `sync` requests persistence of the file before publishing.
pub fn atomicWriteFrom<R: Reader>(path: Path, input: R, sync: Bool = false,
    buffer: ByteBuffer = ByteBuffer(65536)): Result<Int, TransferFailure> {
    if path.name() == None { return Err(TransferFailure(0, Error(IoError(IoErrorKind.Invalid, "atomicWriteFrom")))) }
    val parent = path.parent().map { it.bytes() } ?? b"."
    val created = beforePublish(createTempFile(parent, prefix: ".lyra-"))?
    val temporary = Path.fromBytes(created.path).unwrap()
    var published = false
    defer { if !published { val _ = removeFile(temporary) } }
    val count = fillTemporary(created.file, input, buffer, sync)?
    beforePublish(rename(temporary, path, replace: true), count)?
    published = true
    Ok(count)
}
