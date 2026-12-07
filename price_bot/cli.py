from __future__ import annotations

from pathlib import Path
from typing import Annotated

import typer
import uvicorn
from rich.console import Console
from rich.table import Table

from price_bot.config import load_settings

app = typer.Typer(help="Vaulthalla object-storage pricing profile tooling.")
db_app = typer.Typer(help="Database commands.")
sources_app = typer.Typer(help="Provider source commands.")
console = Console()


@db_app.command("init")
def db_init() -> None:
    from price_bot.db.migrations import init_db

    init_db()
    console.print("[green]Database schema initialized.[/green]")


@sources_app.command("list")
def sources_list() -> None:
    from price_bot.providers import all_fetchers

    table = Table(title="Provider sources")
    table.add_column("Provider")
    table.add_column("Kind")
    table.add_column("Source")
    table.add_column("Fixture")
    for fetcher in all_fetchers():
        for source in fetcher.sources():
            table.add_row(
                fetcher.provider_key,
                source.kind,
                source.url or "none (no public price list)",
                source.fixture_name or "-",
            )
    console.print(table)


@app.command()
def refresh(
    provider: Annotated[str | None, typer.Option(help="Provider key to refresh.")] = None,
    live: Annotated[bool, typer.Option(help="Allow live provider requests.")] = False,
) -> None:
    """Fetch every provider's live pricing source, parse it and store its profiles."""
    from price_bot.db.store import Store
    from price_bot.providers import selected_fetchers
    from price_bot.providers.base import make_catalog_version

    settings = load_settings()
    if not (live or settings.live_enabled):
        # There is no offline refresh: published rates only ever come from a live fetch.
        console.print(
            "[red]refresh fetches the providers' live pricing sources: pass --live or set "
            "PRICE_BOT_LIVE=1.[/red] To test parsers offline, use "
            "`price-bot check-sources --fixture-dir tests/fixtures/providers`."
        )
        raise typer.Exit(code=2)
    store = Store.from_settings(settings)
    catalog_version = make_catalog_version()

    failed: list[str] = []
    with store.session() as session:
        store.seed_provider_sources(session)
        for fetcher in selected_fetchers(provider):
            if not fetcher.requires_fetch:
                with session.begin_nested():
                    profiles = fetcher.manual_profiles(catalog_version)
                    store.upsert_profiles(session, profiles)
                console.print(
                    f"[green]{fetcher.provider_key}[/green]: no public price list; "
                    f"{len(profiles)} manual profile(s)"
                )
                continue
            # One provider's broken source (a pricing page that changed shape, a network error)
            # must not keep the others from refreshing: each provider runs in its own savepoint.
            # A failure is recorded, and the provider's latest successful profiles stay published,
            # marked with the failure (publish/freshness.py).
            try:
                with session.begin_nested():
                    result = fetcher.fetch_live()
                    snapshot = store.record_fetch_result(session, fetcher, result, settings.raw_dir)
                    profiles = fetcher.profiles_from(result, catalog_version, snapshot.sha256)
                    store.upsert_profiles(session, profiles)
            except Exception as exc:  # noqa: BLE001 -- reported per provider, exit status below
                error = f"{type(exc).__name__}: {exc}"
                store.record_fetch_failure(session, fetcher, error)
                failed.append(fetcher.provider_key)
                console.print(
                    f"[red]{fetcher.provider_key}[/red]: refresh failed, latest successful "
                    f"profiles kept: {error}"
                )
                continue
            console.print(
                f"[green]{fetcher.provider_key}[/green]: stored snapshot {snapshot.sha256[:12]} "
                f"and {len(profiles)} profile(s)"
            )
        session.commit()
    if failed:
        console.print(f"[red]Refresh failed for: {', '.join(failed)}[/red]")
        raise typer.Exit(code=1)


@app.command("check-sources")
def check_sources(
    provider: Annotated[str | None, typer.Option(help="Provider key to check.")] = None,
    live: Annotated[bool, typer.Option(help="Fetch the providers' live sources.")] = False,
    fixture_dir: Annotated[
        Path | None, typer.Option(help="Parse committed fixtures instead of fetching.")
    ] = None,
) -> None:
    """Parse each provider's source and print the rates read. Never touches the database."""
    from price_bot.normalizer.rating_profile import profile_json_dict
    from price_bot.providers import selected_fetchers

    if (fixture_dir is None) == (not live):
        raise typer.BadParameter("pass exactly one of --live or --fixture-dir")
    failed: list[str] = []
    for fetcher in selected_fetchers(provider):
        if not fetcher.requires_fetch:
            continue
        try:
            result = fetcher.load_fixture(fixture_dir) if fixture_dir else fetcher.fetch_live()
            profiles = fetcher.profiles_from(result, "check", "check")
        except Exception as exc:  # noqa: BLE001 -- reported per provider, exit status below
            failed.append(fetcher.provider_key)
            console.print(f"[red]{fetcher.provider_key}[/red]: {type(exc).__name__}: {exc}")
            continue
        for profile in profiles:
            meters = profile_json_dict(profile)["meters"]
            rates = ", ".join(
                f"{key}={item['tiers'][0]['rate']}/{item['tiers'][0]['rate_unit']}"
                for key, item in sorted(meters.items())
            )
            console.print(f"[green]{profile.profile_id}[/green] ({result.mode}): {rates}")
    if failed:
        console.print(f"[red]Parse failed for: {', '.join(failed)}[/red]")
        raise typer.Exit(code=1)


@app.command()
def normalize(
    provider: Annotated[str | None, typer.Option(help="Provider key to normalize.")] = None,
) -> None:
    """Re-derive profiles from each provider's latest successful live fetch (no requests)."""
    from price_bot.db.store import Store, iso_utc
    from price_bot.providers import selected_fetchers
    from price_bot.providers.base import FetchResult, make_catalog_version

    settings = load_settings()
    store = Store.from_settings(settings)
    catalog_version = make_catalog_version()

    with store.session() as session:
        for fetcher in selected_fetchers(provider):
            if not fetcher.requires_fetch:
                profiles = fetcher.manual_profiles(catalog_version)
            else:
                run = store.latest_successful_fetch(session, fetcher.provider_key)
                if run is None or not run.raw_blob_uri:
                    console.print(
                        f"[yellow]{fetcher.provider_key}[/yellow]: no successful live fetch stored; "
                        "nothing to normalize"
                    )
                    continue
                source = fetcher.sources()[0]
                result = FetchResult(
                    source=source,
                    payload=store.read_snapshot_payload(run.raw_blob_uri),
                    content_type=None,
                    mode="live",
                    fetched_at=iso_utc(run.finished_at),
                )
                profiles = fetcher.profiles_from(result, catalog_version, run.raw_sha256)
            store.upsert_profiles(session, profiles)
            console.print(f"[green]{fetcher.provider_key}[/green]: normalized {len(profiles)} profile(s)")
        session.commit()


@app.command()
def publish(
    out: Annotated[Path, typer.Option(help="Output directory for public v1 artifacts.")] = Path(
        "public/v1"
    ),
) -> None:
    from price_bot.db.store import Store
    from price_bot.publish.artifacts import publish_catalog

    settings = load_settings()
    store = Store.from_settings(settings)
    with store.session() as session:
        manifest = publish_catalog(session, store, out, settings)
        session.commit()
    console.print(f"[green]Published[/green] {manifest.profile_count} profiles to {out}")


@app.command("mirror-artifacts")
def mirror_artifacts_command(
    out: Annotated[Path, typer.Option(help="Output directory for mirrored public v1 artifacts.")],
    source: Annotated[
        Path | None,
        typer.Option(help="Source public v1 artifact directory. Defaults to PRICE_BOT_PUBLIC_DIR."),
    ] = None,
    include_public_key: Annotated[
        bool,
        typer.Option(help="Copy the configured public key as public-key.pem."),
    ] = False,
) -> None:
    from price_bot.publish.artifacts import mirror_artifacts

    settings = load_settings()
    mirror_artifacts(
        source or settings.public_dir,
        out,
        settings,
        include_public_key=include_public_key,
    )
    console.print(f"[green]Mirrored[/green] signed artifacts to {out}")


@app.command()
def serve(
    host: Annotated[str, typer.Option(help="Bind host.")] = "127.0.0.1",
    port: Annotated[int, typer.Option(help="Bind port.")] = 8080,
) -> None:
    uvicorn.run("price_bot.api.main:create_app", factory=True, host=host, port=port)


@app.command()
def validate(manifest: Annotated[Path, typer.Argument(help="Path to manifest.json")]) -> None:
    from price_bot.publish.artifacts import validate_manifest

    validate_manifest(manifest, load_settings())
    console.print(f"[green]Validated[/green] {manifest}")


@app.command()
def estimate(
    profile: Annotated[Path, typer.Option(help="Rating profile JSON path.")],
    usage: Annotated[Path, typer.Option(help="Usage JSON path.")],
) -> None:
    from price_bot.normalizer.estimator import estimate_from_files

    result = estimate_from_files(profile, usage)
    console.print_json(data=result.model_dump(mode="json"))


app.add_typer(db_app, name="db")
app.add_typer(sources_app, name="sources")


if __name__ == "__main__":
    app()
