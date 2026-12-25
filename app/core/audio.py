import asyncio
from http import HTTPStatus

from fastapi import HTTPException, Request, status

from app.core import adpcm

PCM_CONTENT_TYPE = "application/octet-stream"
ADPCM_CONTENT_TYPE = "audio/x-ima-adpcm"


async def read_pcm16le_body(
    request: Request,
    *,
    max_bytes: int,
    too_large_detail: str,
    empty_detail: str = "Audio must not be empty",
    invalid_sample_detail: str = "Audio must contain complete 16-bit PCM samples",
    allow_adpcm: bool = False,
) -> bytes:
    """Reads 16 kHz mono 16-bit PCM, or (with allow_adpcm) IMA ADPCM blocks
    (see app.core.adpcm), which are decoded to PCM."""
    content_type = request.headers.get("content-type", "")
    media_type = content_type.partition(";")[0].strip().lower()
    if allow_adpcm and media_type == ADPCM_CONTENT_TYPE:
        return await _read_adpcm_body(
            request,
            max_bytes=max_bytes,
            too_large_detail=too_large_detail,
            empty_detail=empty_detail,
        )
    if media_type != PCM_CONTENT_TYPE:
        raise HTTPException(
            status_code=status.HTTP_415_UNSUPPORTED_MEDIA_TYPE,
            detail=(
                f"Content-Type must be {PCM_CONTENT_TYPE} or {ADPCM_CONTENT_TYPE}"
                if allow_adpcm
                else f"Content-Type must be {PCM_CONTENT_TYPE}"
            ),
        )
    return await _read_pcm_body(
        request,
        max_bytes=max_bytes,
        too_large_detail=too_large_detail,
        empty_detail=empty_detail,
        invalid_sample_detail=invalid_sample_detail,
    )


async def _read_adpcm_body(
    request: Request,
    *,
    max_bytes: int,
    too_large_detail: str,
    empty_detail: str,
) -> bytes:
    # The largest encoded body whose PCM still fits in max_bytes, rounded up
    # to whole blocks.
    max_blocks = -(-max_bytes // (adpcm.SAMPLES_PER_BLOCK * 2))
    encoded = await _read_body(
        request,
        max_bytes=max_blocks * adpcm.BLOCK_BYTES,
        too_large_detail=too_large_detail,
    )
    if not encoded:
        raise HTTPException(status_code=status.HTTP_400_BAD_REQUEST, detail=empty_detail)
    try:
        pcm = await asyncio.to_thread(adpcm.decode_blocks, encoded)
    except adpcm.AdpcmError as error:
        raise HTTPException(
            status_code=status.HTTP_400_BAD_REQUEST,
            detail="Audio is not valid IMA ADPCM",
        ) from error
    if len(pcm) > max_bytes:
        raise HTTPException(
            status_code=HTTPStatus.REQUEST_ENTITY_TOO_LARGE,
            detail=too_large_detail,
        )
    return pcm


async def _read_body(request: Request, *, max_bytes: int, too_large_detail: str) -> bytes:
    content_length = request.headers.get("content-length")
    if content_length is not None and content_length.isdecimal():
        if int(content_length) > max_bytes:
            raise HTTPException(
                status_code=HTTPStatus.REQUEST_ENTITY_TOO_LARGE,
                detail=too_large_detail,
            )

    body = bytearray()
    async for chunk in request.stream():
        if len(body) + len(chunk) > max_bytes:
            raise HTTPException(
                status_code=HTTPStatus.REQUEST_ENTITY_TOO_LARGE,
                detail=too_large_detail,
            )
        body.extend(chunk)
    return bytes(body)


async def _read_pcm_body(
    request: Request,
    *,
    max_bytes: int,
    too_large_detail: str,
    empty_detail: str,
    invalid_sample_detail: str,
) -> bytes:
    audio = await _read_body(request, max_bytes=max_bytes, too_large_detail=too_large_detail)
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

    return audio
