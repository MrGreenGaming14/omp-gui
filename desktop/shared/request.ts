export interface Request<Args extends unknown[], Name extends string = string> {
  channel: `omgui:${Name}`;
  parse(args: readonly unknown[]): Args;
}

export function requestsFor<Api>() {
  return function request<Name extends keyof Api & string,
    const Args extends Api[Name] extends (...args: infer A) => unknown ? A : unknown[]>(
    name: Name,
    arity: number,
    parse: (args: readonly unknown[]) => Args,
  ): Request<Args, Name> {
    return {
      channel: `omgui:${name}`,
      parse(args) {
        if (args.length !== arity) throw new TypeError(`${name} expects ${arity} arguments`);
        return parse(args);
      },
    };
  };
}
