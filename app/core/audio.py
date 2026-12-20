from http import HTTPStatus

from fastapi import HTTPException, Request, status


async def read_pcm16le_body(
    request: Request,
    *,
    max_bytes: int,
    too_large_detail: str,
    empty_detail: str = "Audio must not be empty",
    invalid_sample_detail: str = "Audio must contain complete 16-bit PCM samples",
) -> bytes:
    content_type = request.headers.get("content-type", "")
    if content_type.partition(";")[0].strip().lower() != "application/octet-stream":
        raise HTTPException(
            status_code=status.HTTP_415_UNSUPPORTED_MEDIA_TYPE,
            detail="Content-Type must be application/octet-stream",
        )

    content_length = request.headers.get("content-length")
    if content_length is not None and content_length.isdecimal():
        if int(content_length) > max_bytes:
            raise HTTPException(
                status_code=HTTPStatus.REQUEST_ENTITY_TOO_LARGE,
                detail=too_large_detail,
            )

    audio = bytearray()
    async for chunk in request.stream():
        if len(audio) + len(chunk) > max_bytes:
            raise HTTPException(
                status_code=HTTPStatus.REQUEST_ENTITY_TOO_LARGE,
                detail=too_large_detail,
            )
        audio.extend(chunk)

    if not audio:
        raise HTTPException(
            status_code=status.HTTP_400_BAD_REQUEST,
            detail=empty_detail,
        )
    if len(audio) % 2:
        raise HTTPException(
            status_code=status.HTTP_400_BAD_REQUEST,
            detail=invalid_sample_detail,
        )

    return bytes(audio)
