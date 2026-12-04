% Przykład do testu konwertera MATLAB -> Axiom (axiom migrate przyklad.m)
v = [3 9 2 7];
[m, i] = max(v);
fprintf('max %g na pozycji %d, element %g\n', m, i, v(i));
[~, j] = min(v);
fprintf('min na pozycji %d\n', j);
f = @(t) t.^2 + 1;
fprintf('f(3) = %g\n', f(3));
g = @sqrt;
fprintf('g(16) = %g\n', g(16));
A = [1 2 3; 4 5 6];
[r, c] = size(A);
fprintf('%d x %d, A(2,3) = %g, A(end,1) = %g\n', r, c, A(2, 3), A(end, 1));
s = 0;
for k = 1:numel(v)
    s = s + v(k);
end
[q, w] = podziel(17, 5);
fprintf('suma %g, 17 = 5*%d + %d\n', s, q, w);
if s > 10
    disp('duzo');
else
    disp('malo');
end

function [q, r] = podziel(a, b)  % iloraz i reszta
    q = floor(a / b);
    r = a - q * b;
end
